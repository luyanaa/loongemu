#!/usr/bin/env bash
# Build the minimal AArch64 UEFI app and boot it under the system QEMU's
# edk2 firmware. This is the reference guest environment for LATA's ARM64
# machine model: edk2-aarch64-code.fd on qemu-system-aarch64 -M virt is the
# baseline a Linux/UEFI boot profile must reproduce (PSCI 0.2 hvc, GICv2,
# PL011, armv8-timer, fw-cfg; dump the reference DTB with
#   qemu-system-aarch64 -M virt,dumpdtb=<file>).
#
# Verified flow (macOS, Homebrew LLVM + QEMU):
#   clang --target=aarch64-pc-windows-msvc -ffreestanding -nostdlib
#   lld-link -MACHINE:ARM64 -SUBSYSTEM:EFI_APPLICATION -ENTRY:efi_main
#   -drive file=fat:rw:<dir> + -device virtio-blk-device
#
# Notes from getting this working:
#   - newfs_msdos only accepts a raw device (rc=1, silent, on a plain file),
#     and macOS cannot mount msdos without the msdosfs kext; a hand-written
#     FAT16 volume did not get an FS0 from edk2 either. QEMU's vvfat
#     (file=fat:rw:<dir>) is the reliable path: edk2 binds it as FS0.
#   - UEFI's ConOut is the PL011 serial under -display none, so the app's
#     OutputString lands in the serial log. The PL011 on virt is at
#     0x9000000 (the app also writes one raw byte as a ran-at-all marker).
#   - Copy edk2-arm-vars.fd before attaching it read-write; never point
#     pflash at the file inside $(brew --prefix)/share/qemu.
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK="${TMPDIR:-/tmp}/lata-uefi-aarch64"
QEMU="${QEMU_BIN:-qemu-system-aarch64}"
CODE_FD="${CODE_FD:-$(dirname "$(command -v "$QEMU")")/../share/qemu/edk2-aarch64-code.fd}"
[ -f "$CODE_FD" ] || CODE_FD="/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
VARS_FD_TEMPLATE="${VARS_FD_TEMPLATE:-$(dirname "$CODE_FD")/edk2-arm-vars.fd}"

CLANG="${CLANG:-clang}"
LLD_LINK="${LLD_LINK:-lld-link}"
command -v "$CLANG" >/dev/null || CLANG="$(brew --prefix llvm)/bin/clang"
command -v "$LLD_LINK" >/dev/null || LLD_LINK="$(brew --prefix llvm)/bin/lld-link"

mkdir -p "$WORK/esp/EFI/BOOT"
rm -f "$WORK/app.o" "$WORK/BOOTAA64.EFI"

"$CLANG" --target=aarch64-pc-windows-msvc -ffreestanding -nostdlib -O2 \
    -c "$DIR/app.c" -o "$WORK/app.o"
"$LLD_LINK" -MACHINE:ARM64 -SUBSYSTEM:EFI_APPLICATION -ENTRY:efi_main \
    -NODEFAULTLIB -OUT:"$WORK/BOOTAA64.EFI" "$WORK/app.o"
cp "$WORK/BOOTAA64.EFI" "$WORK/esp/EFI/BOOT/"

# startup.nsh: the BDS boot option can miss the fresh disk on first boot
# (vars not yet populated), so the UEFI Shell picks the app up on any boot.
printf 'FS0:\\EFI\\BOOT\\BOOTAA64.EFI\r\n' > "$WORK/esp/startup.nsh"

cp "$VARS_FD_TEMPLATE" "$WORK/vars.fd"

LOG="$WORK/serial.log"
"$QEMU" -M virt -cpu cortex-a53 -m 512M \
    -drive if=pflash,format=raw,file="$CODE_FD",readonly=on \
    -drive if=pflash,format=raw,file="$WORK/vars.fd" \
    -drive if=none,file="fat:rw:$WORK/esp",format=raw,id=hd \
    -device virtio-blk-device,drive=hd \
    -display none -monitor none -nic none -serial "file:$LOG" -no-reboot \
    >/dev/null 2>&1 &
QEMU_PID=$!
sleep 18
kill -KILL "$QEMU_PID" 2>/dev/null || true
wait "$QEMU_PID" 2>/dev/null || true

if grep -qa "LATA-UEFI: hello" "$LOG"; then
    echo "uefi-aarch64: PASS (app ran and printed via ConOut)"
    exit 0
fi
echo "uefi-aarch64: FAIL - no app output in $LOG" >&2
cat -v "$LOG" | sed 's/\^\[\[[0-9;]*[A-Za-z]//g' | tail -20 >&2
exit 1
