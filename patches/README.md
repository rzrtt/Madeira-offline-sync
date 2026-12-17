# Madeira's Wine patches

Changes to Wine (the `wine` submodule, branch `madeira-lgpl`) that this
repository carries as patches. `apply.sh` applies every `wine-*.patch` here,
in file-name order, to the `wine` working tree. `tools/build/build-wine.sh`,
`build/wine-i386/build.sh` and `build/ntdll-unix/build.sh` run it before they
use that tree, so the unix side linked into the app and the PE DLLs are built
from the patched sources, locally and in CI. A patch that is already applied
is skipped, and `apply.sh --revert` takes them out. The `wine` submodule pin
does not change.

| Patch | What it changes |
|---|---|
| `wine-opengl-winios.patch` | opengl32 for the winios WGL driver: OpenGL ES contexts (`unix_wgl.c`), the fixed low image base only for the x86 builds (`Makefile.in`), and wow64 thunks for 32-bit programs that convert every embedded guest pointer with `ios_wow_host_ptr()` (`make_opengl`, regenerated `unix_thunks.c`, `unix_private.h`). Licence notes are in the patch's `LICENSE-MADEIRA.md` hunk. |

Before `apply.sh` existed, the patch was a manual step in `docs/BUILDING.md`
that no build script took. CI therefore linked opengl32's unpatched wow64
thunks into `libntdll_unix.a`, and `virtual_ios.c` binds that table for
32-bit callers: the first wgl call of a 32-bit OpenGL program read
`TEB32->WowTebOffset` through the raw guest address and crashed
(`ldrsw x9, [x8, #0xfdc]` with `x8 = 0x302000`; Hacknet, 2026-12-13).
`build/ntdll-unix/build.sh` now refuses opengl32 objects that do not
reference `ios_wow_base`, and `tests/host/check-opengl-wow64-thunks.py`
checks the build steps, the patched thunks and the pointer conversion.

A patch must apply on the current `wine` pin. When the pin moves, rebase the
patches onto it, or drop a patch the new pin already contains. To regenerate
the opengl32 thunks, run `perl make_opengl` in `wine/dlls/opengl32` with the
patch applied (it downloads the pinned Khronos registry files into
`~/.cache/wine`) and write the result back with
`git -C wine diff -- LICENSE-MADEIRA.md dlls/opengl32 > patches/wine-opengl-winios.patch`.
Changing a Wine patch changes the same CI cache keys as moving the pin
(Wine host tools, the i386 farm, native DXMT, the Windows runtime component).
