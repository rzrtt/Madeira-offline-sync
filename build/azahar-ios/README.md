# Azahar (Nintendo 3DS) for iOS

`build.sh` builds Azahar's emulator core for iOS arm64, with Madeira's bridge (`bridge/`) on top.
Azahar is the maintained continuation of Citra. The result is
`out/libmadeira_azahar.a`: one prelinked object whose only global symbol is
`madeira_emu_azahar`, the `madeira_emu_core` of `app/Madeira/Emulators/madeira_emu.h`.
`docs/emulators/azahar.md` covers the design, the licences, integration and the open work.

- Source: Azahar 2127.1.1, the release's unified source tarball (every submodule included),
  `azahar-unified-source-2127.1.1.tar.xz`, SHA-256
  `ec69549178fe097c26f9a9146f57585ae0134e57f9f3d7ccb2309168d2d6659e`. Its `GIT-COMMIT` must
  name the tag's commit `5f885223e336d9059835cc37255a3999f7dcb042`.
- Patches: `patches/*.patch`, applied in order and described in `patches/README.md`.
- Build: Azahar's own CMake, iOS 17.0 (the app target's deployment target), every frontend,
  network service and audio backend off. Vulkan (on the host's `CAMetalLayer` through
  MoltenVK) and the software renderer are both built in. The bridge is compiled inside Azahar's
  `src/` tree, so that it gets the core's own definitions.
- Link: a dylib link check fails on any symbol nothing provides. Then `ld -r` with
  `-exported_symbol,_madeira_emu_azahar` turns the bridge and every archive member it needs into
  one object, in which every other symbol is local. `nm` checks confirm the single export and that
  nothing calls `mprotect`, `vm_protect` or `pthread_jit_write_protect_np`. A second link of the
  packed archive uses exactly the flags in `out/LINKFLAGS`.

```sh
build/azahar-ios/build.sh                          # macOS with Xcode, CMake >= 3.25, Ninja
AZAHAR_PREPARE_ONLY=1 build/azahar-ios/build.sh    # any host: download, check, unpack, patch
MADEIRA_AZAHAR_SOFTWARE_VIDEO=ON build/azahar-ios/build.sh   # software renderer + video_frame
```

The tarball, the patched source and the build tree go to `toolchains/azahar` (`AZAHAR_WORK`).
The results go to `build/azahar-ios/out` (`AZAHAR_OUT`, ignored by git): the library,
`LINKFLAGS`, `VERSION` and `licenses/` (`licenses.txt` lists the texts). `ci-job.yml` is the
proposed CI job.
