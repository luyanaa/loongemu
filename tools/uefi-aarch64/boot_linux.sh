#!/usr/bin/env bash
# Boot a real ARM64 Linux through the system QEMU's edk2 UEFI firmware.
#
# Chain: edk2-aarch64-code.fd (pflash) reads the -kernel/-initrd/-append
# QEMU passes over fw-cfg (QemuKernelLoaderFsDxe), runs the kernel's EFI
# stub (the Alpine vmlinuz-virt is a PE32+ EFI application), and the kernel
# then netboots to a full Alpine userspace over QEMU's user-network DHCP.
#
# Verified: Alpine 3.20 netboot (vmlinuz-virt 6.6.134 + initramfs-virt)
# reaches "Welcome to Alpine Linux" + login on ttyAMA0 in ~2.5 min, with
# efivarfs mounted - i.e. the UEFI variable services were consumed by the
# guest kernel, not just the firmware's own boot.
#
# For LATA this is the guest profile the machine model must reproduce:
#   - fw-cfg (kernel/initrd/cmdline/vars delivery)
#   - EFI stub boot protocol + UEFI variable services (efivarfs)
#   - PL011 console, GICv2 + PPIs (armv8-timer), virtio-net
#   - the DTB the firmware hands the kernel: dump with
#     qemu-system-aarch64 -M virt,dumpdtb=<file> ... and diff against
#     LATA's generated blob (tools script: tests/dump_lata_dtb_tool.c).
#
# Fetching the kernel (run once, ~35 MB):
#   B=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot
#   curl -LO $B/vmlinuz-virt $B/initramfs-virt $B/modloop-virt
#
# NOTE: a run needs ~3 min; under a tool harness that reaps background
# processes, start QEMU with a process manager (e.g. tools.process.start),
# not with `... &` inside a short-lived shell.
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK="${LATA_UEFI_WORK:-${TMPDIR:-/tmp}/lata-uefi-aarch64}"
QEMU="${QEMU_BIN:-qemu-system-aarch64}"
KERNEL="${KERNEL:-$WORK/vmlinuz-virt}"
INITRD="${INITRD:-$WORK/initramfs-virt}"
REPO="${REPO:-https://dl-cdn.alpinelinux.org/alpine/v3.20/main}"
MODLOOP="${MODLOOP:-https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot/modloop-virt}"
CODE_FD="${CODE_FD:-$(dirname "$(command -v "$QEMU")")/../share/qemu/edk2-aarch64-code.fd}"
[ -f "$CODE_FD" ] || CODE_FD="/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
VARS_FD_TEMPLATE="${VARS_FD_TEMPLATE:-$(dirname "$CODE_FD")/edk2-arm-vars.fd}"

[ -f "$KERNEL" ] || { echo "no kernel at $KERNEL (see fetch note above)" >&2; exit 1; }
[ -f "$INITRD" ] || { echo "no initrd at $INITRD" >&2; exit 1; }
cp "$VARS_FD_TEMPLATE" "$WORK/vars.fd"   # never attach the template in place

LOG="$WORK/linux.log"
rm -f "$LOG"
"$QEMU" -M virt -cpu cortex-a53 -m 1G \
    -drive if=pflash,format=raw,file="$CODE_FD",readonly=on \
    -drive if=pflash,format=raw,file="$WORK/vars.fd" \
    -kernel "$KERNEL" -initrd "$INITRD" \
    -append "console=ttyAMA0 ip=dhcp alpine_repo=$REPO modloop=$MODLOOP" \
    -nic user \
    -display none -monitor none -serial "file:$LOG" -no-reboot \
    >/dev/null 2>&1 &
QEMU_PID=$!

for _ in $(seq 1 40); do
    if grep -qa "login:" "$LOG" 2>/dev/null; then
        echo "uefi-linux: PASS (reached the login prompt)"
        grep -a "Welcome to Alpine\|Kernel .* on an aarch64" "$LOG" | tail -2
        kill -KILL "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
        exit 0
    fi
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        break
    fi
    sleep 10
done
kill -KILL "$QEMU_PID" 2>/dev/null || true
wait "$QEMU_PID" 2>/dev/null || true
echo "uefi-linux: FAIL - no login prompt in $LOG" >&2
tail -c 1000 "$LOG" 2>/dev/null | cat -v >&2
exit 1
