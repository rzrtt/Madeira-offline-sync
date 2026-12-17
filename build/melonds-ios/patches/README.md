# melonDS patches

`build/melonds-ios/build.sh` applies every `*.patch` here, in name order, to a fresh copy of the
pinned melonDS 1.1 source (commit `b86390e4428bf38ce4c1ce0e9ca446d6d25955e8`). A changed patch
gives a fresh copy, so a patch is never applied twice. The patches change melonDS code and are
offered under melonDS's licence (GPL-3.0-or-later); the first two are plain fixes that can go
upstream as they are, the third is Madeira's own JIT mode.

- `0001-spu-free-output-buffer.patch`: `SPU::InitOutput()` mallocs the audio output buffer and
  `SPU::~SPU()` never freed it, so every closed game leaked 8 KB (LeakSanitizer, in the host
  test). The destructor frees it.
- `0002-align-emulated-memory.patch`: without the JIT, the console's main RAM, WRAM, DTCM and
  NWRAM are byte arrays inside the `NDS` object, which melonDS reads and writes as u16, u32 and
  u64 through casts. Nothing aligned them, and they started at an address of 2 mod 4, so every
  32-bit access of emulated memory was misaligned (UBSan, in the host test). arm64 tolerates that,
  but it is undefined behaviour and slower when an access crosses a cache line. The arrays are
  now `alignas(16)`.
- `0003-jit-app-code-memory.patch`: melonDS's ARM64 JIT in the code memory the app hands over,
  for the contract's "Generated code" rules (`app/Madeira/Emulators/madeira_emu.h`). Everything
  is under `MADEIRA_HOST_JIT`, which `bridge/CMakeLists.txt` defines (public on the core, so the
  bridge sees the same `JITArgs`) only when build.sh runs with `MELONDS_JIT=1` on ARM64; without
  it the patch changes nothing.
  - `JITArgs::CodeMemory` (`Args.h`, new `JITCodeMemory`): the RW and RX views of the same
    pages, their size (8 MB at least; the JIT uses at most 32 MB, as upstream) and the
    invalidate callback with its user pointer. The bridge fills it from `host->jit_alloc` and
    `host->jit_invalidate`. It is read once, when the `NDS` is constructed (`ARMJIT` passes it
    to the A64 `Compiler`), so the JIT cannot be switched on later.
  - The A64 `Compiler` writes through RW and runs at RX (`SetCodeBase(rw, rx)`, as the Switch
    port does); the emitter's `FlushIcacheSection` calls the host's invalidate on the RX range
    of everything it wrote (each block, the trampolines, and the whole region after a reset's
    `brk` fill). With the JIT off (no `JITArgs`), the trampolines the constructor always
    generates go to a read-write placeholder (8 MB of address space, a few pages touched) that
    never runs, and a reset does not fill it.
  - Nothing maps executable memory or switches write protection: no `MAP_JIT` code slice
    (`ARMJIT_Global`), no `pthread_jit_write_protect_np` (`ARMJIT::JitEnableWrite/Execute`),
    no `mprotect` (`SetCodeProtectionRange`), no `SIGSEGV`/`SIGBUS` handler for the whole
    process (`ARMJIT_Global::Init`, `RegisterFaultHandler`). build.sh fails if the library
    imports `mprotect`, `pthread_jit_write_protect_np`, `sigaction`, `shm_open` or `vm_protect`.
  - No fast memory (`IsFastMemSupported()` is false, as on Apple upstream), so the emulated
    memory is one private read-write `mmap`, not the `shm_open` mapping plus 8 GB of reserved
    address space that the POSIX path sets up (a sandboxed app may only use `shm_open` under
    its App Group's name).
  - Missing or too small code memory while the JIT is asked for is a programming error of the
    frontend: melonDS logs it and aborts. The bridge only asks with 8 MB or more.
