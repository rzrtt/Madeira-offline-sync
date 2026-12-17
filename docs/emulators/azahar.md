# Azahar: Nintendo 3DS core

Madeira runs 3DS games with Azahar's emulator core, statically linked into the app behind the
host/core contract in `app/Madeira/Emulators/madeira_emu.h` (ABI 1). The build, patches and
bridge are in [`build/azahar-ios`](../../build/azahar-ios/README.md). This document records the
choices, what was verified and what is still open.

Status: first version, built and checked on Linux only. Nothing has run on an iPad yet, and the
iOS build itself has not run (it needs the macOS CI job).

## Why Azahar

Citra's official repositories went offline in March 2024. Azahar is the maintained continuation:
it was formed from PabloMK7's Citra fork and Lime3DS, and it publishes regular releases with
source tarballs. No other maintained Citra successor exists. Madeira pins:

- Azahar **2127.1.1**, tag commit `5f885223e336d9059835cc37255a3999f7dcb042` (2026-12-13)
- `azahar-unified-source-2127.1.1.tar.xz` from the GitHub release, 43,198,400 bytes, SHA-256
  `ec69549178fe097c26f9a9146f57585ae0134e57f9f3d7ccb2309168d2d6659e` (equal to the release's
  `.sha256sum`). The tarball contains every submodule at the commits the tag pins, so no
  submodule is fetched separately. `build.sh` checks the hash and the tarball's `GIT-COMMIT`.

The download redirects from github.com to release-assets.githubusercontent.com.

## Licences

- Azahar as a whole is GPL-3.0 (`LICENSE.txt`). Its source files say "GPLv2 or any later
  version" or GPLv3+. `src/video_core/debug_utils/debug_utils.h` says only "GPLv2"; this looks
  like a header slip in a file that comes from the GPLv2+ Citra code, and it is not
  linked as a separate work. The combination is GPL-3.0-or-later, which fits Madeira's
  GPL-3.0-or-later.
- Built-in libraries: Boost (BSL-1.0), Crypto++ (BSL-1.0), dds-ktx (BSD-2), dynarmic (0BSD), mcl
  and oaknut (MIT), robin-map (MIT), ENet (MIT), faad2 (GPL-2.0-or-later), fmt (MIT), glslang
  (BSD-3 and others), lodepng (zlib), microtar (MIT), nihstro (BSD-3), sirit (BSD-3), SoundTouch
  (LGPL-2.1-or-later), SPIRV-Headers and SPIRV-Tools (MIT, Apache-2.0), teakra (MIT), VMA (MIT),
  Vulkan-Headers (Apache-2.0), xxHash (BSD-2) and zstd (BSD-3). httplib, nlohmann/json
  (MIT) and microprofile (Unlicense) are header-only. All of these are GPL-3.0-compatible.
  `build.sh` copies their texts to `out/licenses` (`build/azahar-ios/licenses.txt`).
- **Open: LibreSSL.** Azahar links LibreSSL for the HLE `http:C` and `ssl:C` services. Its
  OpenSSL/SSLeay licence is generally considered GPL-incompatible (upstream Azahar ships it the
  same way). The remedies are Azahar's `USE_SYSTEM_OPENSSL` with an OpenSSL 3 (Apache-2.0)
  built for iOS, or a patch that removes the two services' TLS. This needs a decision.
- **Open: the converter exception.** Madeira's GPL code may be combined with the proprietary
  `libmetalirconverter.dylib` only through the Madeira Converter Exception
  (`LICENSE-EXCEPTION.md`), which covers author-owned code. Azahar's code belongs to the Citra
  and Azahar contributors, so the exception cannot cover it, the same situation that moved Wine
  to its LGPL branch ([LICENSING.md](../LICENSING.md), obligation 1). Shipping Azahar in an app
  that also carries and loads the converter needs a maintainer and legal decision. This applies
  to every GPL core (melonDS, Eden), not only Azahar.
- `externals/open_source_archives` holds Citra's replacement system archives. Its shared font is
  rendered from Montserrat (OFL-1.1) and GNU Unifont 10.0.05 (GPL-2.0-or-later with the font
  embedding exception) by B3n30/citra_system_archives (GPL-2.0). The app's notices should
  include the OFL text; it is not in the tarball.

## Build

`build/azahar-ios/build.sh` (macOS, Xcode, CMake 3.25+, Ninja):

1. Downloads and checks the tarball, unpacks it to `toolchains/azahar/src-2127.1.1` and applies
   `patches/` (see [patches/README.md](../../build/azahar-ios/patches/README.md)).
2. Configures Azahar for `CMAKE_SYSTEM_NAME=iOS`, arm64, deployment target 17.0. It turns off Qt,
   SDL2, tests, rooms, web services, scripting, the GDB stub, Discord, cubeb, OpenAL, libusb,
   FFmpeg, microprofile and the built-in key blob. Vulkan and the software renderer are on, and
   OpenGL is off (Azahar has none on Apple platforms). Every file gets `-DMADEIRA_AZAHAR=1`. The
   bridge is added inside Azahar's `src/` (patch 0001), so it is compiled with the core's own
   definitions.
3. Builds `madeira_azahar_linkcheck`, a dylib of the bridge and all core libraries with
   `-undefined error`, which exports only `madeira_emu_azahar`.
4. Reads the archives from that link line and prelinks them with the bridge object (`ld -r`,
   `-exported_symbol,_madeira_emu_azahar`). Every other global becomes local, so Azahar's
   fmt, Boost, zstd or LibreSSL cannot clash with the app's, Wine's or another core's copies.
   `libtool -static` packs the result as `out/libmadeira_azahar.a`.
5. Checks the one export and that the object does not import `mprotect`, `vm_protect`,
   `mach_vm_protect`, `vm_remap` or `pthread_jit_write_protect_np`. It then links the archive
   into a test dylib with exactly the app's flags.

## Integration (coordinator)

1. CI: add the job in [ci-job.yml](../../build/azahar-ios/ci-job.yml) to
   `.github/workflows/build.yml`, add `azahar` to the app job's `needs`, and add the two restore
   steps from that file to the app job. In `tests/host/check-ci-component-keys.py`, read the
   `azahar` key recipe like `fex` and `i386`, and add the cases
   `'azahar': ('build/azahar-ios/build.sh', {'azahar', 'ipa'})` and
   `'azahar-contract': ('app/Madeira/Emulators/madeira_emu.h', {'azahar', 'ipa'})`. A copy of the
   workflow with these changes passes both the current and the extended checker.
2. App link (app target, iphoneos only), when `build/azahar-ios/out/libmadeira_azahar.a` exists:
   `-Wl,-force_load,$(SRCROOT)/../build/azahar-ios/out/libmadeira_azahar.a -framework Foundation
   -framework CoreFoundation -lc++`. For example, add a `$(MADEIRA_EMU_LDFLAGS)` next to
   `$(MADEIRA_VULKAN_LDFLAGS)` in `OTHER_LDFLAGS[sdk=iphoneos*]`. The strong
   `madeira_emu_azahar` replaces the weak NULL stand-in in `EmulatorCores.c`.
3. The core loads MoltenVK from the app bundle at run time (`gl/libMoltenVK.dylib`, the file
   `build/moltenvk-ios` already ships), so the app needs no extra Vulkan link. If
   `MADEIRA_VULKAN_LDFLAGS` links a static MoltenVK into the app instead, the core finds
   `vkGetInstanceProcAddr` in the process and uses that.
4. Settings for a game are passed as `config` lines (below). `data_dir` must be the game's (or
   the 3DS system's) persistent folder, and `cache_dir` a folder that may be cleared.

## How the bridge works

- **Session**: Azahar's `Core::System` is a process-wide singleton, so one 3DS game runs at a
  time; a second `create()` fails with a message. `create()` loads the game (`System::Load`, as
  Azahar's own frontends do) and `run()` drives `System::RunLoop()` until `stop()`, the game
  powering off or an error. `destroy()` shuts down whatever is left.
- **CPU**: dynarmic, ARM32 guest on the arm64 host (oaknut emitter). Code memory comes only from
  `host->jit_alloc`. oaknut's `CodeBlock` takes it through a host hook (patch 0004). dynarmic
  writes through the RW alias and computes every address from the RX view (0005); invalidation
  calls `host->jit_invalidate` on the RX range. The JIT sizes its caches to fit the pool (0007):
  44 MiB for an Old 3DS game and 64 MiB for a New 3DS game. When the pool gives less than asked,
  the bridge halves the request down to the 2 MiB minimum. `create()` asks for 2 MiB once and
  frees it again; with no pool (or `cpu_jit = off`), the game runs on Azahar's FastInterp
  interpreter, which is much slower, and the shader JIT is off as well. No fastmem: dynarmic uses
  its generic exception handler on iOS, because the Mach handler would take the task's exception
  ports from the JIT debugger.
- **Shader JIT** (PICA vertex shaders): the same pool. A program that finds the pool full runs
  in the interpreter instead (0010).
- **Video**: Vulkan through MoltenVK on `host->metal_layer` (`VK_EXT_metal_surface`, window type
  MacOS). The layout follows `surface_resized()` (portrait when taller than wide).
  `touch_screen_rect()` returns the bottom screen in surface coordinates normalised to 0..1.
  Built with `MADEIRA_AZAHAR_SOFTWARE_VIDEO=ON`, the core instead uses Azahar's software
  renderer. It sends the top screen (400x240, screen 0) and the bottom screen (320x240,
  screen 1) to `video_frame` as BGRX, and the host draws and maps touch itself.
- **Audio**: Azahar's DSP output (HLE by default) goes straight to `host->audio`: interleaved
  stereo int16 at 32728 Hz, the 3DS's native rate (patch 0008). No microphone (input type Null).
- **Input**: an input engine named `madeira`. Buttons map one to one to `MADEIRA_EMU_BUTTON_*`
  (A, B, X, Y, D-pad, L, R, ZL, ZR, Start, Select, Home). The left stick is the circle pad and the
  right stick the C-stick, both clamped to the unit circle. `touching`/`touch_x`/`touch_y` are the
  bottom touch screen. Motion reports a console lying still.
- **Files**: `data_dir` holds `sdmc/`, `nand/`, `sysdata/`, `cheats/`, `load/` (mods, custom
  textures), `dump/`, `states/` and `config/`. `cache_dir` holds the Vulkan pipeline and shader
  caches (`shaders/`) and Azahar's log (`log/azahar_log.txt`, from the first game of the process).
  Log lines also go to `host->log`. The player's own NAND and system files go in `data_dir/nand`
  and `data_dir/sysdata`; Madeira never provides or downloads them.
- **Encrypted games**: Azahar refuses encrypted game files, even with keys. `create()` fails with
  a message asking the player to decrypt their own dump on their 3DS (for example with
  GodMode9). CIA files are installers, not games, and get their own message. Missing system
  files, a New 3DS game on an Old 3DS setting and bad mods also get messages the player can act
  on.
- **Save states**: Azahar's own format (zstd), written to `path.tmp` and renamed. They are taken
  on the emulation thread between `RunLoop()` calls. While the emulated system has file
  operations in flight, the request waits for up to 5 seconds, and the call returns after at
  most 30 seconds.

### `config` keys

| Key | Default | Meaning |
| --- | --- | --- |
| `cpu_jit` | `on` | dynarmic; `off` forces the interpreter |
| `shader_jit` | `on` | PICA shader JIT (needs the CPU JIT's pool) |
| `new_3ds` | `on` | emulate a New 3DS |
| `lle_applets` | `off` | run system applets from the player's NAND |
| `region` | `auto` | `auto`, `jpn`, `usa`, `eur`, `aus`, `chn`, `kor`, `twn` |
| `cpu_clock` | `100` | CPU clock in percent, 5 to 400 |
| `resolution` | `2` | internal resolution factor, 1 to 10 |
| `linear_filter` | `on` | linear filtering of the output |
| `layout` | `default` | `default`, `single`, `large`, `side`, `hybrid` |
| `portrait_layout` | top full width | `original` for the console's layout |
| `swap_screens` | `off` | swap the top and bottom screens |
| `vsync` | `on` | present with vsync |
| `disk_shader_cache` | `on` | keep pipelines in `cache_dir` |
| `async_shaders` | `off` | compile shaders in the background |
| `custom_textures` | `off` | load texture packs from `data_dir/load/textures` |
| `audio` | `on` | send audio to the host |
| `audio_emulation` | `hle` | `hle` or `lle` (slow) |
| `log_filter` | `*:Info` | Azahar's log filter |
| `vulkan_library` | `moltenvk` | `moltenvk`, `kosmickrisp`, or a path inside the bundle or absolute |

## MoltenVK gaps

Azahar's Vulkan renderer already runs on MoltenVK on macOS and has a fallback for each of these
gaps. Each fallback costs speed, which still has to be measured on iPads:

- No geometry shaders in MoltenVK. Draws that use the 3DS's own geometry shader stage always go
  through Azahar's software vertex path (on every platform). For per-fragment lighting, Azahar
  normally fixes up quaternions in a small geometry shader. Without one, it either uses the
  fragment-shader barycentric extension or falls back to the software vertex path.
- No triangle fans: those draws also take the software vertex path.
- No `logicOp` in Metal: Azahar emulates logic operations in the fragment shader.
- `VK_EXT_index_type_uint8` is turned off for MoltenVK by Azahar (it leaks memory there), so
  8-bit indices are converted to 16-bit.

## Verified (Linux host)

- `AZAHAR_PREPARE_ONLY=1 build.sh`: download check, `GIT-COMMIT` check and all ten patches apply.
  A second run reuses the tree.
- Azahar configured natively on Linux (x86_64) and cross-configured for aarch64 with the bridge in
  its `src/`. In both, dynarmic uses Azahar's patched oaknut. The bridge compiles with Azahar's
  definitions on x86_64 (`-Wall -Wextra -Wshadow`, no warnings) and on aarch64, where the JIT
  paths are compiled. Every patched file compiles for aarch64: dynarmic's arm64 backend, the
  generic exception handler, the arm64 shader JIT, the shader JIT engine, `arm_dynarmic.cpp`,
  `vk_platform.cpp`, the audio sinks and the logging backend.
- A full aarch64 build (position-independent) of every core library linked with the bridge into
  the link-check library with `--no-undefined`, so nothing the bridge or the core uses is
  missing. Under `qemu-aarch64`, that library loaded and returned the right core table.
  `create()` failed cleanly without a Metal layer and without a Vulkan driver, and released
  the session each time.
- dynarmic with the patches ran under `qemu-aarch64`, with code memory from a memfd mapped twice
  (RW and RX, like Madeira's pool). It executed an ARM loop correctly, with block linking. The
  cache shrank to the 6 MiB the pool had, a second JIT failed cleanly with `std::bad_alloc`,
  and nothing wrote to the RX view.
- `tests/host/check-azahar-build.py` and `tests/host/check-azahar-bridge.py` (the latter compiles
  and runs the bridge's helper tests).

Not verified: the iOS build, its link and the `nm` checks (need Xcode), the Apple-only bridge
code (`CFBundle`, `CAMetalLayer.drawableSize`), MoltenVK rendering, audio, input, save states,
JIT under the StikJIT debugger and performance on an iPad.

## Remaining work

1. Run the CI job; fix whatever the first iOS build and link find.
2. On an iPad: a homebrew `.3dsx` first, then the player's own decrypted dumps; check the JIT
   pool sizes against what StikJIT maps, rendering, touch mapping, audio latency and save
   states.
3. Licences: decide on the converter exception for GPL cores and on LibreSSL; add the OFL text
   for the shared font to the app's notices.
4. The contract's `software_video` is fixed per build. A per-session flag would let the app fall
   back to the software renderer when Vulkan fails (ABI change request).
5. The CPU JIT still ends the app if a new process (an LLE applet, or a title launching another)
   finds the JIT pool full. A fallback or a reservation is needed.
6. Motion controls (gyroscope), the software keyboard (Azahar's default applet answers with
   default text), the microphone and the cameras are not connected.
7. CIA installation (`Service::AM::InstallCIA`) for updates and DLC.
8. Performance: FastInterp is far too slow for most games, so without JIT the core is mainly a
   fallback; the `resolution` and `cpu_clock` defaults need tuning on real devices.
