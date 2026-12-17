# Building the app outside GitHub Actions

GitHub's `xcode-27` runners are often busy for hours, and a full Madeira build
needs many of them: LLVM, FEX, Wine, the graphics stack and the runtime
components take hours to compile. Most builds change only the app. This page
describes how another Mac builds just the app from components that GitHub
built and published.

## How it works

1. **GitHub publishes the components.** At the end of the `app` job,
   `tools/build/publish-prebuilt.sh` packs everything the job restored before
   `tools/build-ipa.sh`. That covers LLVM, FEX, the i386 DLLs, the seven runtime
   components, GnuTLS, FFmpeg, FreeType, the pairing library, the Wine host trees
   and DXMT.
   - The step uploads them as a pre-release named `prebuilt-<hash>`.
   - The hash comes from the components' source inputs (`tools/build/prebuilt.py tag`). It is built from the app job's cache keys, evaluated against the committed tree, and from the runtime components' declared inputs.
   - Uploads only happen when that tag does not exist yet, so a new release appears only when a component's sources change.
   - The release holds `prebuilt.tar.zst.*` (zstd-compressed tar, split below 2 GiB), `SHA256SUMS` and `manifest.json`.
   - The manifest records the runtime SDK key, the Xcode version, the commit, the workspace path and the run that built it.
   - **Without a macOS runner:** the workflow `.github/workflows/prebuilt.yml` does the same on a Linux runner for every pull request push. It restores the app job's caches with the app job's keys and paths and publishes them. The macOS environment keys come from the newest caches of the pull request. Linux runners are always available, so a release appears within minutes when the last macOS build left the caches for the current sources. A cache miss stops it without publishing.
2. **Another Mac builds the app.** `tools/build/build-with-prebuilt.sh` runs in a clean checkout and does the following:
   1. Computes the same tag.
   2. Downloads that release and checks it against the checkout and `SHA256SUMS`.
   3. Unpacks it and runs `tools/build-ipa.sh` with `MADEIRA_RUNTIME_REUSE=1` and the release's `MADEIRA_RUNTIME_SDK`.
   4. Checks the IPA: runtime manifest, bundle identifier `com.willfaust.madeora`, and entitlements (written to `dist/entitlements.txt`).

If no release matches the checkout, a component's sources changed since the
last GitHub build. The script stops and says so. Wait until the GitHub build
(Build IPA) of that commit finishes, then start the build again. Changes to the app alone keep
the tag, so the existing release still matches. When a macOS build has already
cached the components of a commit, `prebuilt.yml` publishes them within minutes
of the push.

## Codemagic

`codemagic.yaml` has two workflows. Neither has triggers, so builds start only by hand or through the API.

- **`madeira-probe`:** prints Xcode, the SDK, disk space and tools. It takes about four minutes, most of them Codemagic's own clone with all submodules. The first probe (16 December 2026) showed macOS 27.0.1, Xcode 27.1 (27A9275), 126 GiB free, passwordless `sudo`, `zstd`, `gh` and `cmake`; no `rustc` or `ninja`; the Metal toolchain not yet installed (`build-ipa.sh` downloads it).
- **`madeira-app`:**
  - Moves Codemagic's checkout (with its submodules) to the GitHub runner's workspace path, `/Users/runner/work/Madeira-offline-sync/Madeira-offline-sync`. The restored FreeType (CMake) and FFmpeg (configure stamp) build trees keep that path, and a different one would stop or rebuild them.
  - Runs `build-with-prebuilt.sh`.
  - Moves the checkout back and keeps the IPA as `dist/Madeira-ipa.zip`, with `dist/entitlements.txt` and `dist/build-info.txt`. Codemagic zips the two text files into one `*_artifacts.zip`.
  - Sets `HOMEBREW_NO_AUTO_UPDATE`, `HOMEBREW_NO_INSTALL_UPGRADE`, `HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK` and `HOMEBREW_NO_INSTALL_CLEANUP`. Without them, the `brew install` in `build-ipa.sh` upgrades Python 3.15, OpenSSL and ca-certificates and removes the old versions. After that, Codemagic's own artifact step fails with "Something went wrong", even for a single text file (test build `6b227f6bfbc23bfa74d347a2`, 16 December 2026). Four builds lost their finished IPA that way.
  - Uses Xcode 27.1, the same build (27A9275) as the GitHub image.
  - First good build (16 December 2026, `6b2281b94a63f7ad34a18632`, commit `fe42328d`): about 14 minutes, of them 3 for Codemagic's clone and 9 for unpacking and `build-ipa.sh`. Compared with the GitHub IPA of run 49588192540, it has the same bundle identifiers, versions and entitlements (the app ad-hoc signed with extended-virtual-addressing, increased-memory-limit, allow-jit and get-task-allow; the extensions unsigned) and 1439 identical files. The differences are the console cores (that GitHub build had them on: their licences and a larger `Madeira.debug.dylib`), the code signature, `default.metallib` and `runtime-build.json`.

The personal plan's free minutes are for `mac_mini_m2`: 250 a month since 16 December 2026. Do not add a payment method: builds beyond the free minutes would be billed.

From Windows, `tools/codemagic/build.ps1` starts a build through the Codemagic API, waits for it and downloads the IPA to `Downloads\Madeira-Codemagic` as `Madeira.ipa`, with `entitlements.txt` and `build-info.txt`. `-BuildId <id>` only downloads the files of an earlier build. It reads the API token from the user variable `CODEMAGIC_API_TOKEN` (Codemagic: Account settings > API token):

```powershell
powershell -ExecutionPolicy Bypass -File tools\codemagic\build.ps1
powershell -ExecutionPolicy Bypass -File tools\codemagic\build.ps1 -Workflow madeira-probe
```

## Notes

- **Why `GITHUB_ACTIONS=true`:**
  - The scripts that reuse restored outputs only do so under `GITHUB_ACTIONS=true`. Those are `build-llvm-ios.sh`, `build-fex-ios.sh`, `build-dxmt-ios.sh`, `build/rppairing-ios/build.sh`, and the i386 step in `build-ipa.sh`.
  - Changing those scripts would change their GitHub cache keys and rebuild the components there. `build-with-prebuilt.sh` therefore sets `GITHUB_ACTIONS=true` for the build.
- **Console emulator cores:** not part of the release. They stay off, see `docs/emulators/README.md`.
- **Plain Mac:** the same script works on any Apple-silicon Mac with Xcode 27 and Homebrew, in a checkout at the workspace path above.
