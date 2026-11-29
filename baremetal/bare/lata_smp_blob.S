/* Embeds the two-hart SMP guest as a flat AArch64 image (see
 * lata_smp_guest.S). The Makefile assembles and links it at 0x80000000, which
 * is where lata_machine_load_firmware() places it, then converts it to a raw
 * binary; this object only carries the bytes. */
    .section .rodata
    .balign 8
    .globl lata_smp_guest
    .globl lata_smp_guest_end
lata_smp_guest:
    .incbin "build/lata_smp_guest.bin"
lata_smp_guest_end:
