@ SPDX-License-Identifier: GPL-3.0-or-later
@ The ARM7 half of Madeira's melonDS test ROM (make-testrom.py). melonDS's
@ direct boot loads it at 0x02380000. It reads the touch screen over SPI
@ and leaves the result for the ARM9 at 0x02300000: 0 while the pen is up,
@ else 1 | x << 8 | y << 16 in screen pixels.

    .syntax unified
    .arm
    .text
    .global _start
_start:
    mov     r12, #0x04000000
    mov     r0, #0
    str     r0, [r12, #0x208]           @ IME: no interrupts
    ldr     r4, =0x02300000             @ shared with the ARM9
    ldr     r5, =0x040001C0             @ SPICNT; SPIDATA at +2

loop:
    ldr     r0, =0x04000136
    ldrh    r0, [r0]                    @ EXTKEYIN: bit 6 is 0 while the pen is down
    tst     r0, #0x40
    movne   r6, #0
    bne     2f
    mov     r0, #0xD0                   @ touch controller: X, 12 bits
    bl      tsc_read
    mov     r7, r0, lsr #4              @ 16 steps a pixel
    mov     r0, #0x90                   @ Y, 12 bits
    bl      tsc_read
    mov     r8, r0, lsr #4
    mov     r6, #1
    orr     r6, r6, r7, lsl #8
    orr     r6, r6, r8, lsl #16
2:  str     r6, [r4]
    b       loop

@ tsc_read: r0 = control byte; returns the 12-bit conversion in r0.
@ Clobbers r1-r3.
tsc_read:
    ldr     r1, =0x8A00                 @ SPI on, touch screen, keep chip select
    strh    r1, [r5]
    strb    r0, [r5, #2]
1:  ldrh    r1, [r5]
    tst     r1, #0x80                   @ busy
    bne     1b
    mov     r0, #0
    strb    r0, [r5, #2]                @ clocks out the high bits
1:  ldrh    r1, [r5]
    tst     r1, #0x80
    bne     1b
    ldrb    r2, [r5, #2]
    ldr     r1, =0x8200                 @ release chip select after the next byte
    strh    r1, [r5]
    mov     r0, #0
    strb    r0, [r5, #2]                @ the low bits
1:  ldrh    r1, [r5]
    tst     r1, #0x80
    bne     1b
    ldrb    r3, [r5, #2]
    mov     r0, r2, lsl #5
    orr     r0, r0, r3, lsr #3
    bx      lr

    .ltorg
