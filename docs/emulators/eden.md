# Eden (Nintendo Switch) on iOS: feasibility

Status 2026-12-14: **feasible as a long project; nothing has run yet.** The core
builds as one static library behind `madeira_emu_eden` (`build/eden-ios/`):
nine patches to Eden, a bridge that implements `madeira_emu.h` unchanged, a
build script and a CI job. None of it has been built on a Mac or run on an
iPad: this environment is Linux without network access to most dependency
archives. Everything below says what was checked and how.

## "EdenMX"

There is no project by that name: web searches turned up no repository,
release or announcement. It most likely blends **Eden** (the
yuzu successor) with **MeloNX** (an iOS Switch emulator based on Ryujinx, a
different codebase in C#). Two related efforts exist and neither is a usable
base:

- Eden's own iOS work branch `ios-port-sud` (head 4188417d, 2026-09-18): a
  Sudachi-style port with an Xcode generator and include workarounds, never
  merged, never shown running.
- kiddreads/eden-ios, a community fork built only on CI. Its README says no
  game has ever run, and it toggles W^X with `mprotect`, which Madeira's JIT
  model does not allow.

So the base is upstream Eden from its official GitHub mirror.

## Source, pins and licence

- Source: `https://github.com/eden-emulator/mirror` (the canonical host,
  git.eden-emu.dev, and codeberg.org were refused by this environment's proxy).
  Commit `07f40d5cac635ff102aa6ce9c32572cc20d69959` (2026-09-18), the base of
  the iOS work branch. Eden's master has since moved to C++20 modules (120
  `.ixx` files at bdfc5a12, 2026-12-14), a risk for Apple's toolchain that this
  pin avoids.
- Content pin: SHA-256 `7d9fe8b8d56dc2a6f80f98434524c09ef3a0efe438831d4880a833cbfde749dc`
  of the `shasum -a 256` listing of the 4592 tracked files in byte order of
  path. `build.sh` checks it before patching. GitHub's tarball endpoint was
  refused here, so the pin is on content rather than on an archive.
- Dependencies: Eden's CPMUtil pins each one in `cpmfile.json` (version and
  SHA-512, GitHub archives), builds them from source, and never uses the
  prebuilt `-ci` packages with `CPMUTIL_FORCE_BUNDLED`. List in
  `build/eden-ios/README.md`.
- Exception: the Switch time-zone data (`tzdb` 230326) comes from
  git.eden-emu.dev. GitHub has crueter/tzdb_to_nx 250725.zip (SHA-256
  `c584ffdd4cf2f551a1d0368ae68ba13ac0aa0f0bb7bb190c4a9fbe6482f419cb`), but it
  lacks `binaryList.txt` and `version.txt`, which Eden's time service reads, so
  it is only a fallback through `EDEN_TZDB_PATH`.

### Licence

Eden is GPL-3.0-or-later (files from yuzu GPL-2.0-or-later, dynarmic 0BSD);
the dependencies are MIT, BSD, BSL-1.0, Apache-2.0, Zlib, and FFmpeg
LGPL-2.1-or-later as configured. All of that is compatible with Madeira's
GPL-3.0 and is distributed with the source that builds it (pinned commit,
patches, bridge).

**One point needs the legal review in docs/LICENSING.md before Eden ships.**
Madeira's Converter Exception (LICENSE-EXCEPTION.md) can cover only code whose
copyright the Madeira authors hold. Eden is GPL-3.0-or-later *without* it:
the situation of the GPL-converted Wine fork, which Madeira retired for an
LGPL branch for this reason. Eden has no LGPL option. Linking Eden into the
app binary that is combined with `libmetalirconverter.dylib` (not a GPL
"System Library") is the case the exception exists for, and Eden's copyright
holders have not granted it. Options: the Eden project's permission, builds
with Eden but without the converter, or a separate executable for Eden if the
review accepts that. The patches are offered under Eden's licence; the bridge
is GPL-3.0-or-later WITH the Madeira Converter Exception.

## Shape of the port

- Built: Eden's core libraries (common, core, audio_core, video_core,
  hid_core, input_common, network, shader_recompiler, dynarmic) and their
  dependencies, with `ENABLE_QT`, `ENABLE_SDL3` (patch 0005), cubeb, libusb,
  web service, ReShade, room server and command-line frontend off. The bridge
  is compiled inside Eden's build (patch 0009), so it gets Eden's flags.
- One object, one symbol: the bridge object and every archive are linked with
  `ld -r` and an export list, then wrapped by `libtool`. Every symbol except
  `madeira_emu_eden` becomes local, so Azahar's own dynarmic and Madeira's
  FFmpeg cannot collide with Eden's copies. The app links the archive with
  `-force_load` (the weak stand-in otherwise satisfies the reference).
- Bridge (`build/eden-ios/bridge/eden_bridge.cpp`), modelled on Eden's Android
  frontend: Vulkan on `host->metal_layer` through MoltenVK, opened at run time
  from the app's `gl/libMoltenVK.dylib` (or the `vulkan_library` config line);
  an audio sink that mixes Eden's streams to 48 kHz stereo for `host->audio`
  (patch 0007); the virtual gamepad as handheld or player 1, and touch on the
  Switch screen (`touch_screen_rect` reports where it is); Eden's log through
  `host->log`.

## CPU: JIT pool, not NCE

**NCE is ruled out.** It runs guest code natively and needs fastmem, 4 KiB
host pages, a 39-bit address-space reservation, guest code mapped executable
at fixed addresses, and fault handling. iOS has 16 KiB pages, and executable
memory exists only in Madeira's debugger-prepared pool. Eden enables NCE only
on Android and Linux, so the iOS build has it off without a patch.

**dynarmic on Madeira's pool (patch 0008).** `Dynarmic::SetExternalCodeMemory`
gives dynarmic an allocator; the arm64 backend's code caches then come from
`host->jit_alloc`. Code is written through the RW alias and executed at the RX
address (oaknut already keeps separate write and execute pointers), and
`host->jit_invalidate` runs on the RX range before execution. No `MAP_JIT`,
no `pthread_jit_write_protect_np`, no `mprotect` to executable. Two more parts
of dynarmic emitted code at startup outside the cache: its spin lock (now
plain atomics on iOS) and its fastmem exception handler (the generic, empty
handler on iOS: no fastmem). Eden has **no interpreter**, so `create()` fails
with "Eden needs JIT" when the pool is not attached.

Sizes: four emulated cores each get their own code cache (dynarmic's default
on arm64 is 128 MiB). The bridge asks for `jit_cache_mb` (default 64) per
cache and halves the request down to 8 MiB when the pool is short. Madeira's
pool is 128 MB with a placement chosen for Wine; Eden wants **320 to 384 MB**
with its own placement.

## GPU: MoltenVK gaps

Madeira's MoltenVK is v1.4.2. On an Apple8 GPU (M2) compared with what Eden
asks for:

| Gap | Effect | Workaround |
|---|---|---|
| `geometryShader` | games with geometry shaders draw wrong | none in MoltenVK; KosmicKrisp emulates them (docs/KOSMICKRISP.md, iOS 26+) |
| `shaderCullDistance` | rarely used | ignored |
| `logicOp`, `wideLines`, `primitiveTopologyListRestart`, `provokingVertexLast` | private Metal API only | public-API build: minor artefacts |
| transform feedback, conditional rendering, conservative rasterization | a few games | Eden's fallbacks where it has them |
| `VK_EXT_vertex_input_dynamic_state`, `nullDescriptor` | slower paths | Eden checks the extensions |
| BCn textures | depends on `supportsBCTextureCompression` | Eden decodes BCn when unsupported; ASTC is native on Apple GPUs |

Eden's Vulkan device code already treats MoltenVK as a known driver and
continues when mandatory features are missing. Expect rendering issues in
some games rather than a refusal to start. KosmicKrisp is the longer-term
option, and Eden has a branch for it.

## Memory (iPad14,6, M2, 8 GB)

Eden reserves 4 GiB of guest RAM (the default memory layout, 3285 MiB of it
for the application) and commits pages as the game touches them. With 16 KiB
pages there is no fastmem: patch 0006 makes host memory fall back to the
plain buffer and gives cleared ranges back to the system, so heaps freed by
the game do not stay committed. Rough footprint: Eden itself and the page
tables 0.5 to 1 GB, guest RAM in use 1 to 3 GB, GPU memory and the shader
cache 0.5 to 1.5 GB. Small and medium games (2 to 4 GB) should fit under the
increased-memory-limit ceiling of roughly 5 to 6 GB; the largest games (4.5 to
5.5 GB) are borderline and may be killed. To be measured on the device with
`os_proc_available_memory`. The extended-virtual-addressing entitlement covers
the reservations. Entitlements are unchanged.

## Keys and firmware

The player's own files, never downloaded: `prod.keys` (and optional
`title.keys`) in `<data_dir>/keys/`, firmware NCAs in `<data_dir>/firmware/`,
which the bridge copies into Eden's NAND. NSP, XCI and NCA games fail with a
clear error when `prod.keys` or the firmware is missing
(`firmware_required = false` turns the firmware error into a warning). NRO and
NSO homebrew need neither. Eden's own folders live under `<data_dir>/eden/`,
its shader cache under `<cache_dir>/eden/`.

## The build, and where it is expected to stop

`build/eden-ios/build.sh` fetches and verifies the source, applies the
patches, configures with CMake for iOS (`CMAKE_SYSTEM_NAME=iOS`, arm64,
deployment target 17.0, the app target's), builds the core libraries and the
bridge, links the single-symbol archive, checks its exports, links a test
program against it with system libraries only, and stages licence texts. In
order, the steps most likely to need work on the first CI run:

1. openssl-cmake on iOS (OpenSSL's own `Configure` with `ios64-xcrun`).
2. FFmpeg's own configure and `gmake` for iOS (patch 0004).
3. Boost.Context's assembler for arm64 Mach-O, and Boost.Process with patch 0003.
4. The time-zone data from git.eden-emu.dev, if the runner cannot reach it.
5. libc++: Eden builds with `-fexperimental-library` on Apple; the link check
   shows whether any symbol needs `libc++experimental`, which the iOS
   toolchain may not ship.
6. `ld -r` over many archives with an export list (Xcode's single-object
   prelink uses the same linker mode).
7. Compile errors in Eden code never built for iOS (16 KiB page assumptions,
   Apple branches written for macOS).

## What was verified, and how

- The pin: a shallow fetch of the mirror by full SHA; the content SHA-256
  computed with `sha256sum` and with `shasum -a 256` (the same value).
- Licence: `LICENSE.txt`, `LICENSES/` and the SPDX headers of the pinned tree.
- All nine patches apply in sequence, with `git apply` in a checkout and on a
  plain export, and with GNU `patch`; the result equals the branch they were
  made on. The Boost patch applies to `libs/process/src/shell.cpp` of the
  pinned Boost archive, whose SHA-512 matches `cpmfile.json`.
- Clang 18 syntax checks (host, with `ARCHITECTURE_arm64` and Apple
  conditionals faked) of the patched dynarmic, logging, audio sink, Vulkan
  library and host memory files, and of the bridge against the patched headers
  with `-Wall -Wextra -Wshadow`: no diagnostics in the bridge.
- Host tests: the atomic spin lock (8 threads), the region-clearing logic
  (64 MB, 6 cases), and the bridge helpers (`tests/host/check-eden-ios.py`).
- The bridge's CMake wiring with CMake 3.31 on a mock tree.

Not verified: everything on macOS and iOS (configure, dependency downloads,
compiling, linking, the archive's link flags), and everything at run time
(JIT pool behaviour, MoltenVK device and swapchain, audio, input, memory,
speed). Without fastmem, guest memory goes through the page table; how much
slower that is on an M2 is unmeasured.

## Blockers and risks

- **Not built yet.** The first CI run is the first real test (steps above).
- **JIT pool:** the pool must be attached before `create()`, and its default
  size and placement suit Wine, not Eden (app change, see above).
- **Licence review** for the converter case (above).
- **MoltenVK gaps:** geometry shaders and transform feedback affect specific
  games.
- **Memory** on 8 GB for the largest games.
- **Upstream drift:** Eden master's move to C++ modules makes rebasing
  harder; the pin stays until that works with Apple clang.

## Contract notes (madeira_emu.h, unchanged)

- No interpreter: without the JIT pool `create()` fails with a clear error
  instead of falling back.
- `save_state` and `load_state` return false: Eden has no save states.
- The ABI carries no Vulkan library path; the bridge looks in the app bundle
  (`gl/libMoltenVK.dylib`, then `Frameworks/`) or uses `vulkan_library`.
- One game per process: Eden's `System` is a singleton, so a second `create()`
  fails while one is active.
- Audio is pushed at 48 kHz in 5 ms steps, paced by the core.

## Step plan and estimates

1. First CI build on `xcode-27`, fixing the stops above: 2 to 5 days.
2. App integration: the CI job, `-force_load`, a larger pool with Eden's
   placement, a keys and firmware import screen: 2 to 4 days.
3. Bring-up on the iPad: homebrew (NRO) first, then a small commercial game;
   JIT invalidation, MoltenVK swapchain on the Metal layer, audio, input: 1 to
   3 weeks.
4. Compatibility and speed: shader cache, memory pressure, MoltenVK gaps or
   KosmicKrisp: open-ended, months.
