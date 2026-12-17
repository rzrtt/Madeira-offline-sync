# melonDS (Nintendo DS) for iOS

Status 2026-12-14: **builds and passes its host test on Linux; not yet built for iOS, linked into
the app or run on a device.** `build/melonds-ios/build.sh` builds melonDS 1.1's emulator core and
Madeira's bridge into `libmelonds.a`, which implements the emulator-core contract
`app/Madeira/Emulators/madeira_emu.h` (ABI 1). The first version runs melonDS's interpreter and
software 3D renderer. melonDS's ARM64 JIT, wired to the host's JIT pool, is built only on request
and off until a game's config says `jit = 1` (see "JIT").

**Licence problem, before any release with melonDS in it: see "Licences".**

## What is in the library

- melonDS's emulator core (`src/` of melonDS, without the Qt/SDL frontend, the OpenGL renderers,
  the GDB stub and, by default, the JIT), teakra (the DSi DSP, part of the core) and the bridge
  (`build/melonds-ios/bridge/madeira_melonds.cpp`).
- All of it is prelinked into one object (`ld -r`) that exports only `madeira_emu_melonds()`;
  every other symbol is local. melonDS carries C code whose names other parts of the app also use
  (FatFs, xxHash, which FEX links too, SHA-1, tiny-AES, blip_buf). build.sh fails if anything else
  is exported.
- Source: melonDS 1.1, the latest release (tag `1.1` = commit
  `b86390e4428bf38ce4c1ce0e9ca446d6d25955e8`, 2025-11-18). build.sh fetches that commit (a shallow
  git fetch) and checks the SHA-256 of `git archive --format=tar` of it
  (`f40db55b2a58173e1829a27e2f49c68440115eebcd48ed19a5d45d6bfa4bc717`), then applies
  `build/melonds-ios/patches/` (documented in `patches/README.md`).
- `madeira_emu_core.version` is `1.1 (b86390e)`; extensions `nds`, `dsi`, `ids`, `srl`;
  `software_video` is true.

## Building

```sh
build/melonds-ios/build.sh                       # iOS arm64, on macOS with Xcode
MELONDS_TARGET=host build/melonds-ios/build.sh   # this machine, for the host test
```

- iOS: deployment target 17.0 (the app target's `IPHONEOS_DEPLOYMENT_TARGET`; the IPA build
  passes 18.0, which links it fine), `-O3` (melonDS's release flags) with line tables for crash
  reports. Needs cmake (and ninja, if installed), git and Xcode. It takes a few minutes.
- Output in `build/melonds-ios/out/`: `libmelonds.a`, the `madeira_emu.h` it was built against,
  `melonds.version` (source, patches, target) and `licenses/`. `out/` is written only after the
  library passed its checks, so a failed build leaves no output.
- Work files in `build/melonds-ios/work/` (the verified source tar, the patched tree, the CMake
  build). Both folders are ignored by git. `MELONDS_WORK` and `MELONDS_OUT` move them.
- `MELONDS_JIT=1` compiles the JIT in (ARM64 only, see "JIT"); `MELONDS_SANITIZE=address,undefined`
  is for host builds; `MELONDS_HOST_CROSS=aarch64-linux-gnu` cross-compiles a host build on Linux
  (for the JIT test under qemu-aarch64).
- build.sh fails unless `madeira_emu_melonds` is the only exported symbol, and if the library
  imports `mprotect`, `pthread_jit_write_protect_np`, `sigaction`, `shm_open` or `vm_protect`.

## In CI

`build/melonds-ios/ci-job.yml` holds the job for `.github/workflows/build.yml` and the two steps
for the app job, in build.yml's indentation, with notes on merging them. The job caches
`build/melonds-ios/out` under
`plan19-<SDK key>-melonds-ios-<hash of build.sh, bridge/, patches/, madeira_emu.h>` and uploads it
as `native-melonds-<SDK key>`; the app job restores the cache or downloads the artifact. melonDS
is optional: when its build fails, the job still succeeds without `out/` and the app is built
without melonDS.

## Integration (app side)

Proposed; these are shared files, merged by the coordinator.

- Link: `-Wl,-force_load,<repo>/build/melonds-ios/out/libmelonds.a`, only when that file exists.
  The library needs libc++ (the app already links `libc++.tbd`) and nothing else beyond
  libSystem. One way, next to `MADEIRA_VULKAN_LDFLAGS`:
  - `app/Madeira.xcodeproj/project.pbxproj`, both configurations of the app target:
    `"OTHER_LDFLAGS[sdk=iphoneos*]" = ("$(inherited)", "$(MADEIRA_VULKAN_LDFLAGS)", "$(MADEIRA_EMU_LDFLAGS)");`
    (`tests/host/check-vulkan-opt-in.py` counts the old line and needs the same change);
  - `tools/build/package-ipa.sh`, before `xcodebuild`:
    ```sh
    EMU_LDFLAGS=()
    [[ -f "$ROOT/build/melonds-ios/out/libmelonds.a" ]] && EMU_LDFLAGS+=("-Wl,-force_load,$ROOT/build/melonds-ios/out/libmelonds.a")
    ```
    and `MADEIRA_EMU_LDFLAGS="${EMU_LDFLAGS[*]}"` on the `xcodebuild` line.
- The app's weak `madeira_emu_melonds` stand-in (`app/Madeira/Emulators/EmulatorCores.c`) is
  replaced by the library's strong definition when it is force-loaded.
- Notices: `build/melonds-ios/out/licenses/` holds the texts below; they belong in the bundle's
  `licenses/` and `THIRD-PARTY-NOTICES.txt` ("melonDS 1.1 (b86390e), GPL-3.0-or-later, Copyright
  2016-2025 melonDS team, with teakra (MIT), blip_buf (LGPL-2.1-or-later), FatFs, xxHash
  (BSD-2-Clause), tiny-AES-c (Unlicense), SHA-1 (public domain) and FreeBIOS (BSD-style); source:
  https://github.com/melonDS-emu/melonDS, plus build/melonds-ios/patches").

## Configuration (`start->config`)

`key = value` lines; `#` starts a comment. Booleans take `1`/`0`, `true`/`false`, `yes`/`no`,
`on`/`off`. An unknown key or a bad value is logged as a warning and ignored.

| Key | Values | Default | Effect |
|-----|--------|---------|--------|
| `direct_boot` | boolean | 1 | Start the game directly. 0 boots through the DS menu, which needs the player's `bios7.bin`, `bios9.bin` and `firmware.bin`; without them the game starts directly anyway. |
| `language` | `japanese`, `english`, `french`, `german`, `italian`, `spanish`, `chinese`, or 0-6 | the firmware's (generated: English) | The console language games read from the firmware. |
| `nickname` | up to 10 characters (outside the BMP dropped) | the firmware's (generated: melonDS) | The owner's name in the firmware. |
| `threaded_3d` | boolean | 1 | melonDS's software 3D renderer draws on its own thread. |
| `audio_rate` | 22050-96000 | 48000 | Sample rate of `host->audio`. |
| `audio_interpolation` | `none`, `linear`, `cosine`, `cubic`, `gaussian` | `none` | melonDS's audio interpolation. |
| `audio_bitdepth` | `auto`, `10`, `16` | `auto` | DS audio output resolution (auto: 10-bit for DS games). |
| `stick_dpad` | boolean | 1 | The left stick also works the D-pad, past half-way. |
| `jit` | boolean | 0 | Use the ARM64 JIT, in a build with it; otherwise a warning and the interpreter. |
| `jit_block_size` | 1-32 | 32 | The JIT's longest block, in instructions. |
| `log_level` | `debug`, `info`, `warning`, `error` | `info` | The lowest melonDS log level passed to `host->log`. |

Firmware changes from `language` and `nickname` apply to the copy in memory; a player's
`firmware.bin` is never written.

## Files

In `start->data_dir` (the bridge reads nothing else but the game file; `cache_dir` is unused,
as the software renderer has no caches):

- `<game>.sav`: the battery save, named after the game file without its extension (melonDS's own
  convention, so saves move between them). Read at start; written once the save memory has been
  quiet for two seconds, on pause, when `run()` ends and on destroy. Writes go to a temporary file
  that is renamed over the old one. A save whose size differs from what melonDS uses for the game
  (a save from another emulator, or a game missing from melonDS's list, which then gets 8 KB) is
  loaded as far as it fits; before the first write changes the file's size, the old file is copied
  to `<game>.sav.bak` (`.bak2` to `.bak9` if taken; if all are taken, the save is not written).
  An unreadable `.sav` fails the start, so a game never overwrites a save the bridge could not
  read.
- `bios7.bin` (16 KB), `bios9.bin` (4 KB), `firmware.bin` (128, 256 or 512 KB): the player's
  dumps, used when present. Absent: melonDS's FreeBIOS (BSD-style, Gilead Kutnick) and a firmware
  generated by melonDS; games start directly. Present but of the wrong size or unreadable: the
  start fails with a reason, so a broken dump is not silently replaced.

States go where the host says (`save_state(path)`); they are melonDS's own format (magic `MELN`,
savestate version 13.0, about 19 MB; states with another major version are refused). A state is written to a
temporary file and renamed. `load_state` checks the file before touching the game; if melonDS
fails half-way through a state, the game goes back to where it was. The game's pending save is
written before a state loads. A state carries the save memory of its time; melonDS would write
that to the `.sav` at once. The bridge does not: the `.sav` keeps the player's last real save
until the game saves again (then it holds the state's save memory plus the new write, as on a
real cartridge).

DSi-only games (unit code 3, DSiWare) are refused at `create`: this build runs melonDS in DS mode
only. DSi-enhanced games run as DS games.

## Input, video, sound, timing

- Buttons: A, B, X, Y, L, R, Start, Select and the D-pad map to the DS keys; the left stick works
  the D-pad past half-way (`stick_dpad`); `MADEIRA_EMU_BUTTON_LID` held = lid closed (melonDS's
  lid interrupt fires only on a change). Other buttons are ignored.
- Touch: `touch_x`/`touch_y` 0...1 over the touch screen become DS pixels 0-255 / 0-191, clamped.
- Video: every frame, `video_frame` for screen 0 (top) and screen 1 (touch screen), 256x192,
  stride 1024, B, G, R, X bytes as the contract asks (melonDS's 6-bit colour scaled to 8 bits).
- Sound: interleaved s16 stereo at `audio_rate`, about 802 frames per video frame at 48 kHz, after
  each frame.
- Timing: `run()` paces itself to the DS's 59.8261 Hz (263 lines of 2130 cycles at 33.513982 MHz
  per frame); after a stall of more than four frames it drops the backlog instead of running fast.
  `pause()` stops between frames (and writes the save); `stop()` ends `run()` with 0. When the
  game powers the console off, `run()` returns 0; GBA mode returns 2, a crash of the emulated
  console 3.

## Threads

melonDS runs on the host's `run()` thread; with `threaded_3d`, its 3D renderer has one more
thread (user-interactive QoS on Apple). The state calls take melonDS between two frames.
Host callbacks are never made while the bridge holds melonDS's lock. melonDS's `Platform::Log`
messages go to the most recently created instance's `host->log`, one line each, at most 60 a
second.

## JIT

Wired up, tested on Linux (aarch64 under qemu), **not yet on a device**, so it is off twice:

- **Built only with `MELONDS_JIT=1`.** The default library (and CI) has no JIT. To try it on an
  iPad, change the default in `build/melonds-ios/build.sh` (`JIT="${MELONDS_JIT:-0}"` to `1`);
  the CI cache key follows build.sh. A JIT build costs memory even with the JIT off: melonDS's
  block tables (`ARMJIT`, inside `NDS`) take about 75 MB, all of it touched at every reset, and
  every write to emulated memory checks them, which makes the interpreter a little slower.
- **Used only with `jit = 1`** in the game's config, and only when the host's pool gives at least
  8 MB (the bridge asks for 32, then 16, then 8 MB); otherwise a warning and the interpreter.

`patches/0003-jit-app-code-memory.patch` (details in `patches/README.md`) makes melonDS keep the
contract: code memory only from `host->jit_alloc`, code written through the RW alias and run at
RX, `host->jit_invalidate` on the RX range of every block (and of the trampolines, and of the
whole region after a reset); no `MAP_JIT`, no `pthread_jit_write_protect_np`, no `mprotect`, no
fault handler, no fast memory (as upstream on Apple), and plain private memory for the emulated
RAM instead of `shm_open`. The memory goes back with `host->jit_free` after melonDS is destroyed.
`jit_block_size` sets the longest block (32 instructions by default).

## Licences

melonDS is GPL-3.0-or-later (Copyright 2016-2025 melonDS team, https://melonds.kuribo64.net).
Its parts in this library: teakra (MIT, Weiyi Wang), blip_buf (LGPL-2.1-or-later, Shay Green),
FatFs (ChaN's 1-clause BSD-style licence), xxHash (BSD-2-Clause, Yann Collet), tiny-AES-c
(Unlicense), SHA-1 (public domain, Steve Reid) and FreeBIOS (BSD-style, Gilead Kutnick 2013).
A JIT build adds Dolphin's ARM64 emitter (GPL-2.0-or-later). All are compatible with GPL-3.0;
build.sh copies their texts to `out/licenses/`. The bridge and Madeira's patches are
GPL-3.0-or-later.

**The problem.** Madeira's own code is GPL-3.0-or-later with an additional permission
(`LICENSE-EXCEPTION.md`) for combining it with Apple's proprietary Metal Shader Converter
(`libmetalirconverter.dylib`), which the app loads into its own process (`docs/LICENSING.md`,
obligation 1). That permission covers only code whose copyright holders granted it, and
melonDS's authors have not. Linked into the app's executable, melonDS becomes part of the same
combined work as the converter, which GPL-3.0 alone does not allow to be conveyed. This was the
reason Wine moved to its LGPL branch. Not legal advice, and not decided here; possible ways are a
written permission from melonDS's copyright holders (many contributors), an app build without
the converter when melonDS is in it, or melonDS in a separate program. Until the licensing review
in `docs/LICENSING.md` has settled this, an app with melonDS linked in should not be distributed.

## Verification

- Linux x86_64 (2026-12-14), `python3 tests/host/check-melonds-core.py`: build.sh with
  `MELONDS_TARGET=host` builds the core and bridge with gcc 13 and makes everything but
  `madeira_emu_melonds` local (`ld -r`, `objcopy`); a C harness (`build/melonds-ios/tests/
  harness.c`) drives the library through the contract with a test ROM written for it
  (`build/melonds-ios/tests/`, assembled by clang, free to redistribute): the core table;
  refusals (missing, tiny and DSi-only games, a 5-byte `bios7.bin`); both screens with the ROM's
  exact colours; A button; touch at (0.5, 0.25) arriving as DS pixel (128, 48), and clamping;
  59.5 frames a second measured; 802.3 audio frames per video frame at 48 kHz; pause; the ROM's
  EEPROM save written to `testrom.sav` on pause and found by the next session; a save state
  round trip (the ROM's frame counter goes back); bad and cut-off states refused with the game
  going on; a loaded state not written over the `.sav`; a 100-byte save kept as `.bak`; stop,
  destroy, destroy without run. `--sanitize` runs the same with AddressSanitizer and UBSan.
- JIT, `check-melonds-core.py --jit`: build.sh with `MELONDS_JIT=1` cross-compiles for aarch64
  Linux (gcc 13); the harness, run under qemu-aarch64 8.2, gives the library a JIT pool like the
  app's (a memfd mapped twice, RW and RX) and runs the first session with `jit = 1`: the same
  checks pass with the JIT on (paced at 59.5 frames a second, even under qemu), 51
  `jit_invalidate` calls fell inside the pool, the core never wrote to the RX view (it is mapped
  without write permission), and `jit_free` got the memory back at destroy; the later sessions
  run the JIT build with the JIT off.
- Not verified: the iOS build (Xcode, Apple's `ld -r` with `-exported_symbol`; with
  `MELONDS_JIT=1` it was never compiled against the iOS SDK), linking into the app, and anything
  on an iPad: speed of the interpreter on device, the JIT with the real pool, real games, touch
  and audio through the app's host.

## Not offered (first version)

DSi mode, local wireless and Wi-Fi, the microphone (games hear silence), GBA-slot add-ons, the
OpenGL renderers, rumble, cheats, the DS menu's settings being kept (firmware changes last until
the game closes), and melonDS's own savestate undo.
