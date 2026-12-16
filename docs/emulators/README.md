# Console games: melonDS, Azahar and Eden in Madeira

Madeira can play Nintendo DS, 3DS and Switch games through three emulator cores:
melonDS (DS), Azahar (3DS, Citra's successor) and Eden (Switch). Each core is a
static library built by `build/<core>-ios/build.sh` with a bridge that
implements the contract in `app/Madeira/Emulators/madeira_emu.h`. This page is
the app side: how a console game is added, started, shown, heard and
controlled, and how a core is linked.

A build without any core is exactly the app it was before: nothing in the
interface names a console, no folder is created, and Windows games behave as
they did.

## The pieces

| File (`app/Madeira/Emulators/`) | What it does |
| --- | --- |
| `madeira_emu.h` | The contract between Madeira and a core (ABI 1). |
| `EmulatorCores.c` | Weak stand-ins for `madeira_emu_melonds/azahar/eden` that return NULL. A force-loaded core replaces its stand-in. |
| `EmulatorHost.h/.c` | The host side in C, so nothing on a core's threads touches Swift: table checks, the JIT pool allocator, frame mailboxes, the audio ring with rate conversion, player 1's input, the run and input threads, `[console]` log lines. |
| `ConsoleSystem.swift` | The three consoles, which are linked, their folders and game files. |
| `ConsoleSession.swift` | Play's path after JIT (`ConsoleLaunch`), the app run's pool (`ConsoleJIT`), the running game (`ConsoleSession`): pause, save states, Quit. |
| `ConsoleScreen.swift` | The game view: the Metal layer, the screen layout, the touch screen, the renderer for software frames. |
| `ConsoleAudio.swift` | AVAudioEngine pulling from the C ring. |
| `ConsoleControls.swift` | The on-screen controls per console and orientation; button labels. |
| `ConsoleLibrary.swift` | The library's + menu, the game list, a console game's details page, the in-game menu. |
| `Emulators.xcconfig` | The linker variables a core's library is passed in. |

Existing files changed for this, each in a few lines: `Library.swift` (three
optional `LibraryEntry` fields, the poll and Quit of a console session, the
in-game menu, the + menu and the details page), `ContentView.swift` (Play on a
console game, the session's game view, the console's button labels),
`Madeira-Bridging-Header.h` and the Xcode project.

## Folders

Per console, `<id>` being `nds`, `3ds` or `switch`; created at app start only
for a linked core, never moved or removed:

| Folder | Holds |
| --- | --- |
| `Documents/consoles/<id>/games/` | The player's game files. The Files app shows it as Madeira › consoles › `<id>` › games. Subfolders are listed too. |
| `Documents/consoles/<id>/` | The core's `data_dir`: its saves, `states/` (the in-game menu's save states, `<game file>.<slot>.state`), and the player's own BIOS, firmware and keys where the core expects them. |
| `Library/Caches/consoles/<id>/` | The core's `cache_dir`: shader and pipeline caches, which iOS may purge. |

Madeira never downloads, asks for or ships games, BIOS, firmware or keys. A
core that misses one fails `create()` with a one-line reason, which Play shows.

## A console game in the library

A console game is a `LibraryEntry` with `consoleSystem` ("nds", "3ds",
"switch") and `consoleGame` (the file, relative to Documents). Both are
optional, so `madeira-library.json` files written before keep decoding.
`relativePath` holds the same path; it never names a file in drive_c, so the
Windows-only work on entries passes it by, and the recommended Windows settings
are skipped for it (`LibraryModel.save`, `applyRecommendations`). A third
optional field, `consoleControls`, keeps the on-screen layouts the player
edited, per orientation. The entry's `config` holds the game's emulator options
(`key = value` lines, the contract's `start->config`).

With a core linked, the library's + becomes a menu: Windows program (the
executable browser, as before) or a game for each linked console, listing the
files in that console's games folder by the core's extensions. Choosing one adds
it and opens its details page: Play, title, touch controls, the emulator and its
version, emulator options, Remove (the file, saves and states stay).

## Play

1. `ContentView.launchLibraryEntry` hands a console game to
   `launchConsoleEntry`: one session at a time, and JIT on Play
   (`jitReadyForLaunch`), as for a Windows game.
2. `ConsoleLaunch.start` starts the library session (`LibraryModel.begin`: the
   starting screen, the game's control settings, the 0.5 s poll), puts the
   console's controls on screen, and goes off the main thread.
3. `ConsoleJIT.take`: the first console game of the app run takes the JIT pool
   through the debugger (`StikJITHelper.allocatePool`), sized for the largest
   linked core (DS 64 MB, 3DS 256 MB, Switch 384 MB), detaches the debugger at
   once and restores the network the JIT shortcut changed, as the Windows path
   does. The pool's holes are excluded. Later console games reuse the pool.
4. `madeira_console_create/open/run`: the core's `create()` gets the game, the
   folders and the options; `run()` blocks on a thread of its own (16 MB stack,
   user-interactive QoS); an input thread sends player 1 every 4 ms when it
   changed.
5. The starting screen ends with the first software frame, or two seconds after
   a Vulkan core started (its frames are not seen by the host).
6. Quit (in-game menu, or Close session on the starting screen) calls `stop()`;
   when `run()` has returned, the core is destroyed off the main thread, its pool
   blocks are freed and the library comes back. A core that does not stop within
   10 s gets the force close offer. A `run()` that returns non-zero by itself is
   reported as an error.

A Windows game after a console game needs a restart (the existing one session
per run rule), and so does a console game after a Windows game, whose pool is
Wine's.

## Picture

A software core (`software_video = true`) delivers BGRX frames through
`video_frame`; they wait in a three-slot mailbox per screen. `ConsoleRenderer`
takes the newest at the display's rate (CADisplayLink, up to 60 Hz), uploads it
into a BGRA8 texture and draws each screen into its place, scaled with linear
filtering. Layout (`ConsoleScreenLayout`): a DS's screens are stacked in
portrait and side by side in landscape; a 3DS's 400x240 screen sits over its
320x240 one; a Switch's screen is fitted. In portrait the screens sit above the
on-screen controls; in landscape, with two screens, a layout that keeps the
touch screen clear of the controls is chosen when it costs at most a quarter of
the picture's scale.

A Vulkan core (`software_video = false`) gets `ConsoleScreenHost`'s CAMetalLayer
from `metal_layer()` and renders into it through MoltenVK. The layer lives for
the app's life, so a view rebuilt by SwiftUI only re-parents it. The host view is
sized to the picture's place and the core hears of each new pixel size through
`surface_resized`; touches are mapped through its `touch_screen_rect`.

## Input

Physical controllers and the on-screen controls both reach player 1 through
`GamepadInput` (slot 0 of `WiniosGamepad`), exactly as for a Windows game; the
C host reads slot 0 and maps it by position to the console's buttons
(`madeira_console_map_pad`): XInput A (bottom) is the console's B, B (right) A,
X (left) Y, Y (top) X; LB/RB are L/R, the triggers ZL/ZR (on a DS, L/R), Menu
and View are Start and Select (Switch: Plus and Minus), the guide button Home,
the stick clicks L3/R3. A DS has no stick: the left stick presses the D-pad.
While the library's menu owns the controller, the game sees a pad at rest.

The on-screen controls are `TouchControlsModel`'s, drawn and edited by the same
overlay; only their labels change during a console session. The built-in layout
is made for the console and the screen at hand (D-pad, face buttons, sticks for
3DS and Switch, a C-stick nub for 3DS, L/R and ZL/ZR, Select/Start/Home), again
after each rotation, and keeps clear of the session's menu button. An edit made
with Edit controls is kept for the game and that orientation; Default controls
forgets it. Gesture zones and named Windows layouts are off during a console
session. A finger on the touch screen (one at a time, the stylus) is sent as
0...1 coordinates from its top left.

## Sound

A core hands over 16-bit stereo at its own rate. The C host converts it to the
output's rate (linear interpolation) into a ring of 32768 frames, primes 40 ms
before playing, skips ahead when more than 150 ms are queued and plays silence
when it runs dry. `ConsoleAudio` pulls from it on the audio thread through an
AVAudioSourceNode. The audio session is Playback with 10 ms slices; the engine is
restarted after an interruption or a route change, and the session is released
at the end so other apps' audio may resume.

## In-game menu

Opening it pauses the game (so does leaving Madeira). It has the controls'
settings (touch controls, opacity, size, button style, Edit controls, Default
controls), three save state slots with their dates (Load asks first; a failed
save or load says so), and Quit game.

## Linking a core

CI builds a core's library, then passes it to `xcodebuild` in its variable from
`Emulators.xcconfig`, on the command line (`tools/build/package-ipa.sh`): the
xcconfig sets each variable empty, which an environment variable does not
override. The xcconfig is the base configuration of the app target's Debug and
Release, and its `OTHER_LDFLAGS` reach the link through the target's
`$(inherited)`:

```sh
xcodebuild ... \
  MADEIRA_EMU_MELONDS_LDFLAGS="-Wl,-force_load,$PWD/build/melonds-ios/out/libmelonds_madeira.a" \
  MADEIRA_EMU_AZAHAR_LDFLAGS="-Wl,-force_load,$PWD/build/azahar-ios/out/libazahar_madeira.a" \
  MADEIRA_EMU_EDEN_LDFLAGS="-Wl,-force_load,$PWD/build/eden-ios/out/libeden_madeira.a"
```

The library paths are examples: use the path the core's build script writes.
`-force_load` is required: no code in the app names a core's table function, so
without it the linker leaves the bridge out and the weak stand-in stays.
Anything else a core needs goes in the same variable (another static library,
`-framework X`). Metal, QuartzCore, IOSurface, AudioToolbox, CoreVideo and
libc++ are linked already. A Vulkan core brings and links its own MoltenVK
(the app has none linked; Mesa's in `gl/` is a separate dylib): a second copy
of MoltenVK in the process would clash, so check `gl/` before shipping both.

CI builds and links the cores only when the repository variable
`MADEIRA_EMU_CORES` is `1` (Settings, Secrets and variables, Actions,
Variables). It is unset for now: the first IPA with all three cores linked
(build run 49588192540, iPadOS 27.2.1) stopped at launch with SIGABRT while
dyld ran the app's static initializers (`dyld4::LibSystemHelpers::callInitializer`),
so one of the cores' C++ static initializers aborts the process before `main`.
Without the variable the three core jobs are skipped, the app job restores no
core cache and finds no core library, the weak stand-ins stay, and no console
appears in the app.

## Adding a core

1. Build the core as a static library with a bridge exporting one function,
   `madeira_emu_<core>()`, that returns its `madeira_emu_core` table
   (`abi = MADEIRA_EMU_ABI`, the right `system`, `create`, `run`, `stop` and
   `destroy` at least, a NULL-terminated `extensions` list).
2. Pass the library in its `MADEIRA_EMU_<CORE>_LDFLAGS` as above.
3. A fourth console would also need a value in `madeira_emu_system`, a weak
   stand-in in `EmulatorCores.c`, a case in `madeira_console_core`
   (EmulatorHost.c) and in `ConsoleSystem`, with its screens and controls.

The host checks a table before use (ABI, system, required entry points,
extensions) and logs once why one is not used; the console then stays hidden.

## Logs

Every line of the host and of a core goes to Madeira's log with a `[console]`
prefix; a core's lines are limited to a burst of 200, then 50 a second. A
session's end logs its frame count and the audio ring's underruns, skips and
drops.

## Tests

`tests/host/check-emulator-host.py` builds the C host on Linux against a fake
core: the pool allocator (with a real double-mapped RX/RW pool executing
generated code), the pad mapping, table checks, frames under load, the session's
life, audio conversion and timing, a build with no core and the weak stand-ins
in a static archive. `tests/host/check-emulator-app.py` checks the project,
the bridging header and the Swift wiring by source. The Swift code is
type-checked by the macOS CI build.
