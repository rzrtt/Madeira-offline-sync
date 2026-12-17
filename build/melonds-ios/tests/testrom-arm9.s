@ SPDX-License-Identifier: GPL-3.0-or-later
@ The ARM9 half of Madeira's melonDS test ROM (make-testrom.py), written for
@ the bridge's host test. melonDS's direct boot loads it at 0x02000000.
@
@ The top screen (2D engine A in VRAM display mode, bank A) shows four areas:
@   rows   0-63             blue; red while A is held
@   rows  64-127            green when the save memory held "MDRA" at boot,
@                           yellow when this run wrote it
@   rows 128-191, x 0-127   the frame counter n: blue = n & 31, green = (n >> 5) & 31
@   rows 128-191, x 128-255 the pen: black when up; when down red = x >> 3,
@                           green = y >> 3, blue = 31
@ Colours are BGR555: red in bits 0-4, green 5-9, blue 10-14.
@ The ARM7 half (testrom-arm7.s) leaves the pen state at 0x02300000.

    .syntax unified
    .arm
    .text
    .global _start
_start:
    ldr     sp, =0x02200000
    mov     r12, #0x04000000            @ I/O registers
    mov     r0, #0
    str     r0, [r12, #0x208]           @ IME: no interrupts
    mov     r0, #0x80
    strb    r0, [r12, #0x240]           @ VRAMCNT_A: bank A on, LCDC at 0x06800000
    mov     r0, #0x20000
    str     r0, [r12]                   @ DISPCNT_A: VRAM display from bank A

    bl      eeprom_check
    cmp     r0, #0
    ldrne   r11, =0x03E0                @ green: found
    bne     1f
    bl      eeprom_write
    ldr     r11, =0x03FF                @ yellow: written now
1:  mov     r10, #0                     @ frame counter

frame:
    @ once per frame, at the start of VBlank (line 192)
2:  ldrh    r0, [r12, #6]               @ VCOUNT
    cmp     r0, #192
    beq     2b
3:  ldrh    r0, [r12, #6]
    cmp     r0, #192
    bne     3b
    add     r10, r10, #1

    ldr     r0, =0x04000130
    ldrh    r0, [r0]                    @ KEYINPUT: 0 = held
    tst     r0, #1
    ldreq   r1, =0x001F                 @ A held: red
    ldrne   r1, =0x7C00                 @ blue
    ldr     r0, =0x06800000
    mov     r2, #64
    mov     r3, #256
    bl      fill

    mov     r1, r11
    ldr     r0, =0x06808000             @ row 64
    mov     r2, #64
    mov     r3, #256
    bl      fill

    and     r1, r10, #31
    mov     r1, r1, lsl #10             @ blue = n & 31
    and     r2, r10, #0x3E0
    orr     r1, r1, r2                  @ green = (n >> 5) & 31
    ldr     r0, =0x06810000             @ row 128
    mov     r2, #64
    mov     r3, #128
    bl      fill

    ldr     r0, =0x02300000
    ldr     r4, [r0]                    @ bit 0: pen down; bits 8-15 x; 16-23 y
    tst     r4, #1
    moveq   r1, #0                      @ pen up: black
    beq     4f
    mov     r1, r4, lsr #8
    and     r1, r1, #0xFF
    mov     r1, r1, lsr #3              @ red = x >> 3
    mov     r2, r4, lsr #16
    and     r2, r2, #0xFF
    mov     r2, r2, lsr #3
    orr     r1, r1, r2, lsl #5          @ green = y >> 3
    orr     r1, r1, #0x7C00             @ blue = 31
4:  ldr     r0, =0x06810100             @ row 128, x 128
    mov     r2, #64
    mov     r3, #128
    bl      fill
    b       frame

@ fill: r0 = first pixel, r1 = colour, r2 = rows, r3 = pixels per row (a
@ multiple of 8); rows are 512 bytes apart. Clobbers r0-r9.
fill:
    orr     r1, r1, r1, lsl #16
    mov     r4, r1
    mov     r5, r1
    mov     r6, r1
    mov     r7, r1
1:  mov     r8, r0
    mov     r9, r3
2:  stmia   r8!, {r4-r7}
    subs    r9, r9, #8
    bgt     2b
    add     r0, r0, #512
    subs    r2, r2, #1
    bgt     1b
    bx      lr

@ spi: one byte over the cartridge's AUXSPI. r0 = byte out, r1 = AUXSPICNT
@ (0xA040 keeps the chip selected for the next byte, 0xA000 releases it
@ after this one). Returns the byte in, in r0. Clobbers r1-r3.
spi:
    ldr     r2, =0x040001A0
    strh    r1, [r2]                    @ AUXSPICNT
    strb    r0, [r2, #2]                @ AUXSPIDATA
1:  ldrh    r3, [r2]
    tst     r3, #0x80                   @ busy
    bne     1b
    ldrb    r0, [r2, #2]
    bx      lr

@ eeprom_check: r0 = 1 when the save memory starts with "MDRA".
eeprom_check:
    push    {r4-r6, lr}
    ldr     r1, =0xA040
    mov     r0, #0x03                   @ READ, address 0x0000
    bl      spi
    ldr     r1, =0xA040
    mov     r0, #0
    bl      spi
    ldr     r1, =0xA040
    mov     r0, #0
    bl      spi
    mov     r4, #0
    mov     r5, #0
1:  cmp     r5, #3
    ldrlt   r1, =0xA040
    ldrge   r1, =0xA000
    mov     r0, #0
    bl      spi
    mov     r6, r5, lsl #3
    orr     r4, r4, r0, lsl r6
    add     r5, r5, #1
    cmp     r5, #4
    blt     1b
    ldr     r0, =0x4152444D             @ "MDRA"
    cmp     r4, r0
    moveq   r0, #1
    movne   r0, #0
    pop     {r4-r6, pc}

@ eeprom_write: "MDRA" to address 0x0000.
eeprom_write:
    push    {r4-r5, lr}
    ldr     r1, =0xA000
    mov     r0, #0x06                   @ WREN
    bl      spi
    ldr     r1, =0xA040
    mov     r0, #0x02                   @ WRITE, address 0x0000
    bl      spi
    ldr     r1, =0xA040
    mov     r0, #0
    bl      spi
    ldr     r1, =0xA040
    mov     r0, #0
    bl      spi
    ldr     r4, =0x4152444D
    mov     r5, #0
1:  cmp     r5, #3
    ldrlt   r1, =0xA040
    ldrge   r1, =0xA000
    and     r0, r4, #0xFF
    bl      spi
    mov     r4, r4, lsr #8
    add     r5, r5, #1
    cmp     r5, #4
    blt     1b
    pop     {r4-r5, pc}

    .ltorg
