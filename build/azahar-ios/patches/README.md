# Azahar patches

`build/azahar-ios/build.sh` applies these patches in order to the Azahar 2127.1.1 unified source
tarball (`patch -p1`). Each patch is offered under the licence of the code it changes: Azahar's
own files are GPL-2.0-or-later, oaknut is MIT and dynarmic is 0BSD. Changes that only matter to
Madeira are marked `Madeira:` in the code or guarded by `MADEIRA_AZAHAR`, which `build.sh`
defines for every source file.

- `0001-cmake-ios-deployment-target-and-bridge.patch`: Azahar forces iOS 14.0 as the deployment
  target; the patch keeps a newer one that the build passes in (Madeira's 17.0). It also adds
  `MADEIRA_BRIDGE_DIR` (`build/azahar-ios/bridge`) as a subdirectory of `src/`, after the core
  libraries. The bridge is then compiled with exactly the definitions the core libraries get from
  `src/CMakeLists.txt` (`ENABLE_VULKAN`, `ENABLE_SOFTWARE_RENDERER` and others change the layout of
  classes the bridge uses).
- `0002-common-apple-helpers-on-ios.patch`: `apple_authorization.cpp` asks macOS for camera and
  microphone permission through AVFoundation. Only the Qt and SDL frontends call it, and Madeira
  declares no camera or microphone use, so it is left out on iOS. `apple_utils.mm` imports
  Cocoa only on macOS. On iOS, `GetRefreshRate` returns 60, because UIScreen may only be used
  on the main thread. The helpers are `PRIVATE` sources of `citra_common` rather than `PUBLIC`:
  as `PUBLIC` sources, every target linking `citra_common` compiled its own copy, and the bridge
  objects and the link-check dylib then defined them twice.
- `0003-vulkan-driver-library-from-frontend-on-apple.patch`: on Apple platforms
  `Vulkan::OpenLibrary` first takes the library from the frontend
  (`GraphicsContext::GetDriverLibrary`), as on Android. An iOS app cannot load `libvulkan.dylib`
  or `libMoltenVK.dylib` by leaf name, so the bridge hands over the MoltenVK in Madeira's bundle
  (`gl/libMoltenVK.dylib`).
- `0004-oaknut-host-code-memory.patch`: on iOS, an app gets executable memory only from a pool
  that a debugger prepared. Madeira's pool has two views of the same pages: code is written
  through the writable view and runs at the executable address. `oaknut::host_code_memory` lets
  the host supply that memory: allocate, release and instruction-cache invalidation. While it is
  set, every new `CodeBlock` takes its memory from the host. It never maps executable memory or
  changes page protection itself (`protect`/`unprotect` do nothing). `wptr()` returns the
  writable view and `ptr()` the executable one. A block can be smaller than requested, down to a
  minimum the caller gives, and `size()` says what it got. Without a host on iOS, a `CodeBlock`
  throws `std::bad_alloc` instead of calling `mmap` with `PROT_EXEC` and `mprotect`.
- `0005-dynarmic-separate-write-view-and-ios-exception-handler.patch`: the arm64 backend writes
  code and patches block links through `mem.wptr()` and computes every address from
  `mem.ptr()`. Upstream passed `mem.ptr()` for both. The code cache takes what the host gave it,
  at least 2 MiB, because `Emit` clears the cache once less than 1 MiB is left. On iOS dynarmic
  uses the generic exception handler, so there is no fastmem: the Mach handler would take over
  the task's exception ports, which the debugger that enables JIT relies on.
- `0006-shader-jit-write-through-writable-view.patch`: the arm64 PICA shader JIT copies its
  finished code to `wptr()`.
- `0007-dynarmic-bounded-code-caches.patch`: each `Dynarmic::A32::Jit` asks for 128 MiB of code
  cache by default; Azahar makes one per CPU core and page table. Under `MADEIRA_AZAHAR`, the JIT
  made before a process exists gets 2 MiB, the application core (0) 32 MiB and the other cores
  8 MiB each. That is 44 MiB for an Old 3DS game and 64 MiB for a New 3DS game, out of Madeira's
  128 MiB pool. dynarmic clears a full cache and starts over.
- `0008-audio-frontend-sink.patch`: `AudioCore::SetFrontendSink` installs a sink that the
  frontend creates; `SinkType::Auto` selects it. The bridge's sink hands each block of samples
  to `host->audio`. cubeb and OpenAL are not built, so nothing opens an audio unit or asks for
  the microphone.
- `0009-logging-line-callback.patch`: `Common::Log::SetLineCallback` adds a logging backend that
  hands each formatted line to the frontend. The bridge passes them on to `host->log`.
- `0010-shader-jit-interpreter-fallback.patch`: when the shader JIT gets no executable memory
  (the host's pool is full), that shader program runs in the interpreter instead of the
  `std::bad_alloc` ending the app. The cache remembers it, so the JIT does not try to compile it
  again.
- `0011-local-tentative-definitions.patch`: three C globals without an initializer stayed global
  in the prelinked core, because `ld -r` keeps such tentative (common) definitions global whatever
  the export list says (and the new linker has no `-d` to turn them into real ones):
  LibreSSL's `sig_app` and `sigx_app`, which only `obj_xref.c` uses, become `static`, and zstd's
  seekable format loses the unused variable `framelog_t` that its `struct ZSTD_frameLog_s`
  definition also declared.

To change a patch: unpack the tarball twice (`AZAHAR_PREPARE_ONLY=1 build.sh` leaves a patched
tree in `toolchains/azahar/src-2127.1.1`), edit a copy and regenerate the file with `diff -u`
and `a/`/`b/` labels. `build.sh` re-extracts the source whenever a patch changes.
