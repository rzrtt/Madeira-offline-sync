# Eden for iOS (Nintendo Switch core)

`build.sh` builds Eden's emulation core for iOS arm64 into
`app/Madeira/libmadeira_eden.a`, one static library whose only global symbol is
`madeira_emu_eden` (`app/Madeira/Emulators/madeira_emu.h`). Eden is the yuzu
successor; its core libraries (common, core, audio_core, video_core, hid_core,
input_common, dynarmic) are built without Qt or SDL, and `bridge/` is the
frontend.

**Status: feasibility build.** Nothing here has run on a Mac or an iPad yet.
The study, the verdict, what was verified and the step plan are in
[docs/emulators/eden.md](../../docs/emulators/eden.md).

## Pins

| What | Pin |
|---|---|
| Eden | `https://github.com/eden-emulator/mirror` (official mirror of git.eden-emu.dev), commit `07f40d5cac635ff102aa6ce9c32572cc20d69959` (2026-09-18) |
| Eden content | SHA-256 `7d9fe8b8d56dc2a6f80f98434524c09ef3a0efe438831d4880a833cbfde749dc` over the `shasum -a 256` listing of all 4592 tracked files (no submodules, no symlinks) |
| Dependencies | Eden's `cpmfile.json` at that commit: versions and SHA-512 per archive, fetched from GitHub by CPMUtil and built from source |
| Time-zone data | `tzdb` 230326 from git.eden-emu.dev (SHA-512 in `cpmfile.json`), or `EDEN_TZDB_PATH` |

The dependencies the core build pulls: Boost 1.92.0 (eden-emulator/ext-boost),
fmt 12.1.0, lz4, zstd, zlib 1.3.2, nlohmann/json 3.12.0, Opus, OpenSSL 3.6.2
(with jimmy-park/openssl-cmake), ENet 1.3.18, cpp-httplib 0.46.0, frozen,
SimpleIni 4.25, SPIRV-Headers and sirit 1.0.5, Vulkan-Headers and
Vulkan-Utility-Libraries 1.4.345, VulkanMemoryAllocator 3.3.0, oaknut 2.0.3 and
FFmpeg (`c7b5f1537d`, decoders h264/vp8/vp9 only). Eden's own tree vendors
dynarmic, stb, the FSR shaders, tz and bc_decoder.

## Licences

Eden is GPL-3.0-or-later (yuzu-era files GPL-2.0-or-later, dynarmic 0BSD,
dependencies MIT/BSD/BSL/Apache-2.0/Zlib, FFmpeg LGPL-2.1-or-later as
configured). The patches modify Eden and are offered under Eden's licence. The
bridge is Madeira's code: GPL-3.0-or-later WITH the Madeira Converter
Exception, version 1. Eden itself carries no such exception, which matters for
the app binary that also links `libmetalirconverter.dylib`: see
docs/emulators/eden.md, "Licence". `build.sh` copies the licence texts to
`app/Madeira/licenses/eden/`.

## Building

On a Mac with Xcode:

    brew install cmake ninja glslang autoconf make coreutils
    build/eden-ios/build.sh

| Variable | Default | |
|---|---|---|
| `EDEN_SRC` | `research/eden` | shallow checkout of the pinned commit (patched in place) |
| `EDEN_BUILD` | `build/eden-ios/obj` | CMake/Ninja build tree |
| `EDEN_CPM_CACHE` | `build/eden-ios/cpm-cache` | downloaded dependency sources |
| `EDEN_TZDB_PATH` | (empty) | unpacked Switch time-zone data instead of git.eden-emu.dev |

Outputs: `app/Madeira/libmadeira_eden.a`, `libmadeira_eden.ldflags` (the
system libraries the archive needs, found by the link check),
`libmadeira_eden.version`, and `app/Madeira/licenses/eden/`. After changing a
patch, delete `research/eden` (the patches are applied once).

How it isolates symbols: the bridge object and every archive of the build go
through one `ld -r` with `bridge/exported_symbols.txt`, so FFmpeg, OpenSSL,
Boost, fmt, dynarmic and the rest become local symbols of one object before
`libtool` wraps it. Azahar's own dynarmic, Madeira's FFmpeg and Mesa cannot
collide with them.

## Patches

- `0001-cmake-ios-cross-build.patch`: a single `CMAKE_OSX_ARCHITECTURES` entry is an ordinary single-architecture build; iOS links no Carbon, Cocoa or IOKit.
- `0002-common-ios-platform-headers.patch`: no `<sys/random.h>` and no IOKit power-source code on iOS.
- `0003-boost-process-no-wordexp-on-ios.patch`: a Boost patch for CPMUtil (`.patch/boost/`) so Boost.Process does not call `wordexp()`, which iOS lacks.
- `0004-ffmpeg-ios-cross-compile.patch`: FFmpeg's own configure cross-compiles for the iOS SDK, without Apple media frameworks.
- `0005-optional-sdl3.patch`: `ENABLE_SDL3=OFF` builds input_common and audio_core without SDL3.
- `0006-host-memory-16k-pages.patch`: with 16 KiB host pages, host memory falls back to the plain buffer (no fastmem) and clearing a region returns its pages to the system.
- `0007-embedder-hooks.patch`: log lines to a callback, the embedder's audio sink for `auto`, and the Vulkan library from `GraphicsContext` on Apple.
- `0008-dynarmic-external-code-memory.patch`: dynarmic's arm64 code caches from an embedder allocator with separate write and execute addresses (Madeira's JIT pool); no exception handler on iOS; an atomic spin lock instead of emitted code.
- `0009-cmake-embedder-dir.patch`: `YUZU_EMBEDDER_DIR` adds an out-of-tree frontend after the core libraries, with their flags.

## Bridge

- `bridge/eden_bridge.cpp`: `madeira_emu_core` for Eden (system `MADEIRA_EMU_SYSTEM_SWITCH`), modelled on Eden's Android frontend.
- `bridge/eden_bridge_util.h`: the parts without Eden dependencies (config lines, button map, JIT sizes, touch rectangle, mixing); tested on the host by `tests/host/check-eden-ios.py`.
- `bridge/CMakeLists.txt`: the bridge target inside Eden's build (patch 0009).
- `bridge/exported_symbols.txt`, `bridge/linkcheck.c`: the export list and the program that proves the archive links on its own.

Game folders: keys in `<data_dir>/keys/prod.keys` (and `title.keys`), firmware
NCAs in `<data_dir>/firmware/`; Eden's own tree under `<data_dir>/eden/`,
shaders under `<cache_dir>/eden/`. Config lines: `vulkan_library`,
`jit_cache_mb` (8 to 128, default 64), `firmware_required` (default true), and
any Eden setting by its config key.

## Integration (for the coordinator)

1. `.github/workflows/build.yml`: add the job in `ci-job.yml` (job-level
   `continue-on-error` while the build is experimental), add `eden` to the app
   job's `needs`, and restore its outputs in the app job:

   ```yaml
         - id: cache-eden
           uses: actions/cache/restore@v4
           with:
             key: plan19-${{ steps.sdk.outputs.key }}-${{ needs.eden.outputs.key }}
             path: |
               app/Madeira/libmadeira_eden.a
               app/Madeira/libmadeira_eden.ldflags
               app/Madeira/libmadeira_eden.version
               app/Madeira/licenses/eden
         - name: Recover Eden outputs from this run
           if: steps.cache-eden.outputs.cache-hit != 'true'
           continue-on-error: true
           uses: actions/download-artifact@v4
           with:
             name: native-eden-${{ needs.plan.outputs.sdk }}
             path: app/Madeira
   ```

2. Linking, only when the archive exists (`tools/build/package-ipa.sh`), with
   `"$(MADEIRA_EMU_LDFLAGS)"` appended to the app target's
   `OTHER_LDFLAGS[sdk=iphoneos*]` (and `tests/host/check-vulkan-opt-in.py`
   updated for that line):

   ```bash
   EMU_LDFLAGS=""
   if [[ -f "$ROOT/app/Madeira/libmadeira_eden.a" ]]; then
     EMU_LDFLAGS+=" -force_load $ROOT/app/Madeira/libmadeira_eden.a $(cat "$ROOT/app/Madeira/libmadeira_eden.ldflags")"
   fi
   # xcodebuild ... MADEIRA_EMU_LDFLAGS="$EMU_LDFLAGS" build
   ```

   `-force_load` is required: the weak stand-in in `EmulatorCores.c` already
   defines `madeira_emu_eden`, so the linker would never pull the archive.
   Expected extra flags: `-lc++` only (no framework; Vulkan is opened at run
   time from `gl/libMoltenVK.dylib`).

3. `.gitignore`:

   ```
   # Eden (build/eden-ios/build.sh)
   research/eden/
   build/eden-ios/obj/
   build/eden-ios/cpm-cache/
   app/Madeira/libmadeira_eden.a
   app/Madeira/libmadeira_eden.ldflags
   app/Madeira/libmadeira_eden.version
   app/Madeira/licenses/eden/
   ```

4. `tests/host/check-ci-component-keys.py`: add `eden` to the jobs whose key
   comes from a `run: echo "key=..."` recipe and to the app job's restored
   templates, with the cases
   `'eden': ('build/eden-ios/build.sh', {'eden', 'ipa'})`,
   `'eden-bridge': ('build/eden-ios/bridge/eden_bridge.cpp', {'eden', 'ipa'})` and
   `'emu-contract': ('app/Madeira/Emulators/madeira_emu.h', {'eden', 'ipa'})`.
   Run `tests/host/check-eden-ios.py` with the other host checks.

5. JIT pool: Eden runs dynarmic on four emulated cores (plus the JIT service
   for some games), each with its own code cache. Ask for a pool of at least
   320 to 384 MB with placement chosen for Eden rather than Wine; with the
   default 128 MB pool the bridge halves each request down to 8 MiB, which
   works but flushes code more often.

6. `THIRD-PARTY-NOTICES.txt`: an Eden section once the core ships.
