# melonDS patches

`build/melonds-ios/build.sh` applies every `*.patch` here, in name order, to a fresh copy of the
pinned melonDS 1.1 source (commit `b86390e4428bf38ce4c1ce0e9ca446d6d25955e8`). A changed patch
gives a fresh copy, so a patch is never applied twice. The patches change melonDS code and are
offered under melonDS's licence (GPL-3.0-or-later); the first two are plain fixes that can go
upstream as they are.

- `0001-spu-free-output-buffer.patch`: `SPU::InitOutput()` mallocs the audio output buffer and
  `SPU::~SPU()` never freed it, so every closed game leaked 8 KB (LeakSanitizer, in the host
  test). The destructor frees it.
- `0002-align-emulated-memory.patch`: without the JIT, the console's main RAM, WRAM, DTCM and
  NWRAM are byte arrays inside the `NDS` object, which melonDS reads and writes as u16, u32 and
  u64 through casts. Nothing aligned them, and they started at an address of 2 mod 4, so every
  32-bit access of emulated memory was misaligned (UBSan, in the host test). arm64 tolerates that,
  but it is undefined behaviour and slower when an access crosses a cache line. The arrays are
  now `alignas(16)`.
