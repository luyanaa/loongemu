/* Embeds the AArch64 Linux Image the caller supplied. The image is not
 * vendored: make lata-linux-extract fetches Alpine's aarch64 vmlinuz-virt and
 * strips the EFI zboot container into build/linux-arm64/Image, so this target
 * is local-only and never part of CI. */
    .section .rodata
    .balign 16
    .globl lata_linux_image
    .globl lata_linux_image_end
lata_linux_image:
    .incbin "build/linux-arm64/Image"
lata_linux_image_end:
