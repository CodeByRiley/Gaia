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
        firmware_dirs=("$QEMU_SHARE")
    else
        firmware_dirs=(/usr/share/edk2/ovmf /usr/share/OVMF /usr/share/qemu)
    fi
    for dir in "${firmware_dirs[@]}"; do
        for pair in 'OVMF_CODE.fd:OVMF_VARS.fd' \
                    'OVMF_CODE_4M.fd:OVMF_VARS_4M.fd' \
                    'edk2-x86_64-code.fd:edk2-i386-vars.fd'; do
            code="$dir/${pair%%:*}"
            vars="$dir/${pair#*:}"
            if [[ -r "$code" && -r "$vars" ]]; then
                UEFI_CODE="$code"
                UEFI_VARS_SRC="$vars"
                break 2
            fi
        done
    done
fi

[[ -s "$UEFI_CODE" ]] || die "UEFI code not found; install edk2-ovmf or set UEFI_CODE"
[[ -s "$UEFI_VARS_SRC" ]] || die "UEFI variables template not found; set UEFI_VARS_SRC"

case "$QEMU_ACCEL" in
    tcg) cpu_args=(-accel tcg,thread=multi,tb-size=128 -cpu max) ;;
    kvm)
        [[ -r /dev/kvm && -w /dev/kvm ]] ||
            die "KVM is not accessible; use QEMU_ACCEL=tcg or check /dev/kvm permissions"
        cpu_args=(-accel kvm -cpu host)
        ;;
    *) die "QEMU_ACCEL must be tcg or kvm" ;;
esac

if [[ "$QEMU_GL" == 1 ]]; then
    gfx_args=(-device "virtio-vga-gl,xres=$QEMU_XRES,yres=$QEMU_YRES"
              -display sdl,gl=on)
else
    gfx_args=(-device "virtio-vga,xres=$QEMU_XRES,yres=$QEMU_YRES"
              -display sdl,gl=off)
fi

disk_args=()
if [[ "$ATTACH_DISK" == 1 ]]; then
    DISK="${DISK:-build/disk-$FS.img}"
    [[ -s "$DISK" ]] || die "disk missing: $DISK (make disk-image ROOTFS_TYPE=$FS)"
    # A real, writable data disk; the ISO is still the boot device.
    disk_args=(-drive "id=gaia-disk,file=$DISK,if=none,format=raw"
               -device ide-hd,drive=gaia-disk,bus=ide.0)
    printf 'Attaching writable disk: %s\n' "$DISK"
fi

# Fresh variable store each boot, as in the old batch launcher. A private
# temporary copy avoids overwriting an existing persistent NVRAM image.
mkdir -p build
UEFI_VARS="$(mktemp build/ovmf-vars.XXXXXX.fd)"
trap 'rm -f -- "$UEFI_VARS"' EXIT
cp -- "$UEFI_VARS_SRC" "$UEFI_VARS"
chmod u+w "$UEFI_VARS"

printf 'QEMU: %s\nUEFI: %s\nAcceleration: %s\nResolution: %sx%s\nISO: %s\n' \
    "$QEMU_BIN" "$UEFI_CODE" "$QEMU_ACCEL" "$QEMU_XRES" "$QEMU_YRES" "$ISO"

"$QEMU_BIN" \
    -machine q35 \
    -drive "if=pflash,format=raw,readonly=on,file=$UEFI_CODE" \
    -drive "if=pflash,format=raw,file=$UEFI_VARS" \
    -cdrom "$ISO" \
    -boot d \
    "${cpu_args[@]}" \
    -smp "$QEMU_CPUS" \
    -vga none \
    -device virtio-serial-pci,id=vserial0,disable-legacy=on \
    -chardev socket,id=clip0,host=127.0.0.1,port=9595,server=on,wait=off \
    -device virtserialport,bus=vserial0.0,nr=1,chardev=clip0,name=gaia.clipboard \
    "${gfx_args[@]}" \
    -serial stdio \
    -m "$QEMU_RAM" \
    -device ich9-usb-ehci1,id=ehci \
    -device usb-tablet,bus=ehci.0 \
    -audiodev sdl,id=snd0 \
    -device sb16,audiodev=snd0 \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=udp:127.0.0.1:5000-:5000 \
    -device e1000,netdev=n0 \
    -object filter-dump,id=f0,netdev=n0,file=net.pcap \
    -rtc base=localtime \
    "${disk_args[@]}"
