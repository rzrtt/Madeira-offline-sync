// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// Weak stand-ins for the three console cores (madeira_emu.h, "Linking").
//
// Each core is a static library that defines one of these functions strongly
// and returns its table. The app links a core's library with -force_load only
// when CI built it (MADEIRA_EMU_<CORE>_LDFLAGS, Emulators.xcconfig); its strong
// definition then replaces the stand-in here. Without -force_load the linker
// would never open the library's member, because the symbol is already
// defined (weakly) by the app. With no core linked every function returns NULL
// and the library offers no console at all, so the app builds and runs with
// any subset of cores.
//
// Kept in a file of its own, apart from the code that calls them
// (EmulatorHost.c): nothing else in this translation unit could be inlined
// against a weak definition by mistake, and a core's agent can see at a
// glance which symbols it must provide.
#include "madeira_emu.h"

__attribute__((weak)) const madeira_emu_core *madeira_emu_melonds(void) { return NULL; }
__attribute__((weak)) const madeira_emu_core *madeira_emu_azahar(void) { return NULL; }
__attribute__((weak)) const madeira_emu_core *madeira_emu_eden(void) { return NULL; }
