# melonDS for iOS

Builds melonDS's Nintendo DS emulator core and Madeira's bridge into one static library,
`out/libmelonds.a`, that implements `app/Madeira/Emulators/madeira_emu.h` and exports only
`madeira_emu_melonds()`. What it does, its configuration keys, files, licences and status:
`docs/emulators/melonds.md`.

- `build.sh`: fetches melonDS 1.1 (commit `b86390e`, checked by SHA-256), applies `patches/`,
  builds with CMake for iOS arm64 (default) or for this machine (`MELONDS_TARGET=host`),
  prelinks, checks the exported symbols and stages `out/`. Work files go to `work/`.
- `bridge/`: `madeira_melonds.cpp` (the contract, the run loop, saves and states, melonDS's
  `Platform` functions) and the `CMakeLists.txt` that builds it with melonDS's core.
- `patches/`: changes to melonDS, each documented in `patches/README.md`.
- `ci-job.yml`: the CI job and app steps for `.github/workflows/build.yml`, to be merged there.
- `tests/`: the host test's C harness and its test ROM (two small ARM assembly files and the
  Python script that makes the ROM). `tests/host/check-melonds-core.py` runs them.

```sh
build/melonds-ios/build.sh                         # on macOS with Xcode: out/libmelonds.a for iOS
python3 tests/host/check-melonds-core.py           # Linux or macOS: host build and test
python3 tests/host/check-melonds-core.py --sanitize
```

The host test needs cmake, a C/C++ compiler and a clang with the ARM target (for the ROM); it
writes its host build to `work/out-host`, never to `out/`.
