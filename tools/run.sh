#!/usr/bin/env bash
# Run Gaia on a native Linux host.
set -Eeuo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

die() { printf 'run: %s\n' "$*" >&2; exit 1; }

FS=fat
ATTACH_DISK=0
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
QEMU_XRES="${QEMU_XRES:-1280}"
QEMU_YRES="${QEMU_YRES:-800}"
QEMU_ACCEL="${QEMU_ACCEL:-tcg}"
QEMU_GL="${QEMU_GL:-1}"
QEMU_CPUS="${QEMU_CPUS:-4}"
QEMU_RAM="${QEMU_RAM:-2048M}"
ISO="${ISO:-dist/x86_64/kernel.iso}"

for arg in "$@"; do
    [[ "$arg" == *=* ]] || die "expected KEY=VALUE: $arg"
    key="${arg%%=*}"
    value="${arg#*=}"
    case "${key^^}" in
        FS) FS="$value" ;;
        ATTACH_DISK) ATTACH_DISK="$value" ;;
        *) die "unknown argument: $key" ;;
    esac
done

case "${FS,,}" in
    fat|fat32) FS=fat ;;
    ext2)      FS=ext2 ;;
    *)         die "unsupported filesystem: $FS" ;;
esac
[[ "$ATTACH_DISK" == 0 || "$ATTACH_DISK" == 1 ]] ||
    die "ATTACH_DISK must be 0 or 1"
[[ "$QEMU_GL" == 0 || "$QEMU_GL" == 1 ]] ||
    die "QEMU_GL must be 0 or 1"

command -v "$QEMU_BIN" >/dev/null || die "QEMU not found: $QEMU_BIN"
[[ -s "$ISO" ]] || die "ISO missing: $ISO (run tools/build.sh first)"

# Use a matched, non-Secure-Boot firmware pair. Fedora supplies OVMF;
# allow QEMU's bundled EDK2 images or an explicit pair for custom installs.
UEFI_CODE="${UEFI_CODE:-}"
UEFI_VARS_SRC="${UEFI_VARS_SRC:-}"
if [[ -n "$UEFI_CODE" || -n "$UEFI_VARS_SRC" ]]; then
    [[ -n "$UEFI_CODE" && -n "$UEFI_VARS_SRC" ]] ||
        die "set both UEFI_CODE and UEFI_VARS_SRC"
else
    if [[ -n "${QEMU_SHARE:-}" ]]; then
