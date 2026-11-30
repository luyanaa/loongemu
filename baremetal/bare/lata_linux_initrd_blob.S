/* Embeds the AArch64 initramfs the caller supplied via LATA_INITRD_PATH
 * (Alpine's initramfs-virt: a gzip cpio the kernel unpacks itself). */
    .section .rodata
    .balign 16
    .globl lata_initrd_image
    .globl lata_initrd_image_end
lata_initrd_image:
    .incbin LATA_INITRD_PATH
lata_initrd_image_end:
