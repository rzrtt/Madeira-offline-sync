// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
// Link check for the Eden core (build/eden-ios/build.sh): a program that needs
// madeira_emu_eden the way Madeira does. It is linked, never run.
#include "madeira_emu.h"

int main(void)
{
    const madeira_emu_core *core = madeira_emu_eden();
    return core && core->abi == MADEIRA_EMU_ABI ? 0 : 1;
}
