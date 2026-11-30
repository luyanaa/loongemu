/*
 * Bare-metal AArch64 two-hart guest for the LATA SMP bring-up image.
 *
 * Contract (the LATR SMP guest's shape, adapted to the LATA machine):
 * hart 0 enters at _start with x0 = DTB (the machine's boot protocol); the
 * driver brings hart 1 up through the machine's spin-table cpu_on primitive
 * (the machine publishes the entry address into hart 1's release word).
 *
 * Shared page at SHARE (0x80001000):
 *   0x00 h0_count    hart 0's counter                expect 8
 *   0x04 h1_count    hart 1's counter                expect 4
 *   0x18 h0_done     hart 0's completion flag        expect 1
 *   0x20 h1_done     hart 1's completion flag        expect 1
 *   0x28 exit_marker the machine exit value          expect 0x5555
 *
 * hart 0 counts 8, waits for hart 1's done flag, then writes the exit
 * marker. hart 1 counts 4, publishes h1_done, parks. The literal-pool
 * addresses are built with movz/movk so the flat binary needs no relocation.
 *
 * Entry layout (the driver's boot and cpu_on use fixed offsets into the
 * flat image, so the entries are a branch table whose targets the assembler
 * resolves -- the offsets cannot drift when the harts' code grows):
 *   0x00  b h0_entry          boot CPU (the machine's firmware_entry)
 *   0x40  b secondary_entry   the driver's cpu_on entry (FIRMWARE_BASE+0x40)
 */
    .section .text
    .globl _start
_start:
    b h0_entry
    .space 0x40 - 4
    b secondary_entry
    .balign 8

h0_entry:
    /* REPRO (the Linux boot's dcache-clean wedge): the loop shape that
     * pinned the boot at one TB - a DC-maintenance helper call inside a
     * cmp/b.lo countdown. SHARE+0x200 counts the iterations; the loop must
     * terminate with the counter at 4 and x0 advanced past x1. */
    movz x3, #0x1200
    movk x3, #0x8000, lsl #16     /* SHARE+0x200: the repro counter */
    movz x0, #0x0f00
    movk x0, #0x8000, lsl #16     /* x0 = 0x80000f00 */
    movz x1, #0x0f10
    movk x1, #0x8000, lsl #16     /* x1 = 0x80000f10: four 4-byte lines */
    mov x2, #4
repro_loop:
    dc cvac, x0
    add x0, x0, x2
    cmp x0, x1
    b.lo repro_loop
    ldr w4, [x3]                  /* w4 = the iteration count */
    str w4, [x3]                  /* park it back (the driver reads it) */
    str w4, [x0, #-0x100]         /* and copy it into the clean range */

    /* x0 = SHARE: inside the machine RAM window (base 0x80000000 + 0x1000). */
    movz x0, #0x1000
    movk x0, #0x8000, lsl #16

    mov w1, #8
h0_loop:
    ldr w2, [x0]
    add w2, w2, #1
    str w2, [x0]
    subs w1, w1, #1
    b.ne h0_loop
    mov w2, #1
    str w2, [x0, #0x18]     /* h0_done */

    /* Wait until hart 1 has published h1_done (poll SHARE+0x20, not the
     * scratch word at SHARE+0x200). */
    movz x0, #0x1020
    movk x0, #0x8000, lsl #16
1:
    ldr x2, [x0]
    cbz x2, 1b

    /* Both harts done: the exit marker into the shared page. (The driver
     * polls this word and routes the machine's exit request -- translated
     * stores are identity-mapped, so a store to the exit device's address
     * would land in raw RAM and never reach the machine model.) */
    movz x0, #0x1000
    movk x0, #0x8000, lsl #16
    mov w2, #0x5555
    str w2, [x0, #0x28]
1:
    b 1b

    .globl secondary_entry
secondary_entry:
    /* hart 1: released by the driver's cpu_on; use the shared-page base as
     * this hart's scratch. */
    movz x0, #0x1000
    movk x0, #0x8000, lsl #16

    mov w1, #4
h1_loop:
    ldr w2, [x0, #4]
    add w2, w2, #1
    str w2, [x0, #4]
    subs w1, w1, #1
    b.ne h1_loop
    mov w2, #1
    str w2, [x0, #0x20]     /* h1_done */
1:
    b 1b
