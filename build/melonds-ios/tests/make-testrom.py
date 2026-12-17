#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build Madeira's melonDS test ROM from testrom-arm9.s and testrom-arm7.s.

usage: make-testrom.py OUT.nds [--unit-code N] [--clang PATH]

The ROM is written for the bridge's host test (tests/host/check-melonds-core.py)
and is free to redistribute; it is not built from or for any game. Its header
looks like a retail cartridge's (ARM9 code at 0x8000, past the secure area),
so melonDS gives it an 8 KB EEPROM save; the game code ZMDT is not in
melonDS's ROM list. --unit-code 3 marks it DSi-only, for the bridge's refusal.

clang assembles both halves (any clang with the ARM target). The code uses
only PC-relative addresses; the one kind of relocation the assembler leaves,
BL to a label in the same section, is resolved here, so no linker is needed.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

ARM9_OFFSET, ARM9_ADDRESS = 0x8000, 0x02000000
ARM7_OFFSET, ARM7_ADDRESS = 0xA000, 0x02380000
ROM_SIZE = 0x10000


def text_section(obj):
    """The .text of a 32-bit little-endian ELF object, its BLs resolved."""
    data = open(obj, 'rb').read()
    if data[:4] != b'\x7fELF' or data[4] != 1 or data[5] != 1:
        raise SystemExit(f'{obj}: not a 32-bit little-endian ELF object')
    shoff, = struct.unpack_from('<I', data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2E)
    sections = [struct.unpack_from('<IIIIIIIIII', data, shoff + i * shentsize) for i in range(shnum)]
    strtab = sections[shstrndx]
    names = data[strtab[4]:strtab[4] + strtab[5]]

    def name(section):
        return names[section[0]:names.index(b'\0', section[0])].decode()

    index = {name(s): i for i, s in enumerate(sections)}
    text_index = index['.text']
    text = sections[text_index]
    code = bytearray(data[text[4]:text[4] + text[5]])
    if '.rela.text' in index:
        raise SystemExit(f'{obj}: unexpected RELA relocations')
    if '.rel.text' in index:
        rel = sections[index['.rel.text']]
        symtab = sections[rel[6]]          # sh_link: the symbol table
        for at in range(rel[4], rel[4] + rel[5], 8):
            offset, info = struct.unpack_from('<II', data, at)
            kind, symbol = info & 0xFF, info >> 8
            _, value, _, _, _, shndx = struct.unpack_from('<IIIBBH', data, symtab[4] + symbol * 16)
            if kind != 28 or shndx != text_index:   # R_ARM_CALL within .text
                raise SystemExit(f'{obj}: relocation type {kind} at {offset:#x} is not supported')
            insn, = struct.unpack_from('<I', code, offset)
            addend = ((insn & 0xFFFFFF) ^ 0x800000) - 0x800000
            target = value + (addend << 2) - offset
            if target & 3 or not -(1 << 25) <= target < (1 << 25):
                raise SystemExit(f'{obj}: BL at {offset:#x} cannot reach its target')
            struct.pack_into('<I', code, offset, (insn & 0xFF000000) | ((target >> 2) & 0xFFFFFF))
    return bytes(code)


def assemble(clang, source, cpu, folder):
    obj = os.path.join(folder, os.path.basename(source) + '.o')
    subprocess.run([clang, f'--target={cpu}-none-eabi', '-c', source, '-o', obj], check=True)
    code = text_section(obj)
    return code + b'\0' * (-len(code) % 4)


def crc16(data):
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('out')
    parser.add_argument('--unit-code', type=int, default=0)
    parser.add_argument('--clang', default=os.environ.get('MELONDS_TEST_CLANG') or shutil.which('clang'))
    args = parser.parse_args()
    if not args.clang:
        raise SystemExit('no clang to assemble the test ROM')

    with tempfile.TemporaryDirectory(prefix='melonds-testrom-') as folder:
        arm9 = assemble(args.clang, os.path.join(HERE, 'testrom-arm9.s'), 'armv5te', folder)
        arm7 = assemble(args.clang, os.path.join(HERE, 'testrom-arm7.s'), 'armv4t', folder)
    if len(arm9) > ARM7_OFFSET - ARM9_OFFSET or len(arm7) > ROM_SIZE - ARM7_OFFSET:
        raise SystemExit('test ROM code does not fit')

    rom = bytearray(ROM_SIZE)
    struct.pack_into('<12s4s2sBB', rom, 0, b'MADEIRATEST', b'ZMDT', b'00', args.unit_code, 0)
    struct.pack_into('<IIII', rom, 0x20, ARM9_OFFSET, ARM9_ADDRESS, ARM9_ADDRESS, len(arm9))
    struct.pack_into('<IIII', rom, 0x30, ARM7_OFFSET, ARM7_ADDRESS, ARM7_ADDRESS, len(arm7))
    struct.pack_into('<II', rom, 0x80, ROM_SIZE, 0x4000)
    struct.pack_into('<H', rom, 0x15E, crc16(rom[:0x15E]))
    rom[ARM9_OFFSET:ARM9_OFFSET + len(arm9)] = arm9
    rom[ARM7_OFFSET:ARM7_OFFSET + len(arm7)] = arm7
    with open(args.out, 'wb') as f:
        f.write(rom)
    print(f'{args.out}: ARM9 {len(arm9)} bytes, ARM7 {len(arm7)} bytes')


if __name__ == '__main__':
    sys.exit(main())
