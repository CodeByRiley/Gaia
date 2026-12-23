#!/usr/bin/env bash
# tools/build_iso.sh — assemble a hybrid UEFI + Legacy BIOS bootable ISO.
set -euo pipefail

cd "$(dirname "$0")/.."

# boot/x86_64/iso holds the tracked grub.cfg template. The ISO itself is
# assembled in a fresh staging tree, so an image left behind by an earlier
# layout (a stale extended.img, the old disk.img) can never ride along.
template_dir=boot/x86_64/iso
kernel=dist/x86_64/kernel.bin
# DISK_IMAGE is what GRUB loads into RAM as the "rootfs" module: the
# essential image for a streamed or minimal ISO, the whole distribution for
# a monolithic one.
disk="${DISK_IMAGE:-build/disk.img}"
# EXTENDED_IMAGE, when set, is stored on the ISO as /boot/extended.img and is
# NOT a Multiboot2 module: the kernel finds the medium again after boot and
# mounts the image read-only from it (kernel/fs/livemedia.h).
extended="${EXTENDED_IMAGE:-}"
# OUT_ISO lets a test build a second, smaller image without replacing this one.
out_iso="${OUT_ISO:-dist/x86_64/kernel.iso}"

iso_dir="$(mktemp -d "${TMPDIR:-/tmp}/gaia-iso.XXXXXX")"
trap 'rm -rf -- "$iso_dir"' EXIT

core_img=build/core.img
efi_img=build/efi.img

die() { printf 'build_iso: %s\n' "$@" >&2; exit 1; }

resolve_tool() {
    local candidate
    for candidate in "$@"; do
        if command -v "$candidate" >/dev/null 2>&1; then
            command -v "$candidate"
            return 0
        fi
    done
    return 1
}

dep_hint() {
    local label="$1"
    die \
        "$label not found on PATH" \
        "  Debian/Ubuntu: sudo apt install grub-pc-bin grub-efi-amd64-bin grub-common xorriso mtools" \
        "  Fedora:        sudo dnf install grub2-pc-modules grub2-efi-x64-modules grub2-tools xorriso mtools" \
        "  Arch:          sudo pacman -S grub libisoburn mtools"
}

# fail fast, with messages that name required dependencies
grub_mkimage="$(resolve_tool grub-mkimage grub2-mkimage || true)"
[ -n "$grub_mkimage" ] || dep_hint "grub-mkimage / grub2-mkimage"

grub_mkstandalone="$(resolve_tool grub-mkstandalone grub2-mkstandalone || true)"
[ -n "$grub_mkstandalone" ] || dep_hint "grub-mkstandalone / grub2-mkstandalone"

for tool in xorriso mformat mmd mcopy; do
    command -v "$tool" >/dev/null || dep_hint "$tool"
done

# locate GRUB modules
grub_candidates=()
[ -n "${GRUB_BIOS_DIR:-}" ] && grub_candidates+=("$GRUB_BIOS_DIR")
# Keep the old override working for existing developer setups.
[ -n "${GRUB_DIR:-}" ] && grub_candidates+=("$GRUB_DIR")
grub_candidates+=(
    /usr/lib/grub/i386-pc
    /usr/lib/grub2/i386-pc
    /usr/local/lib/grub/i386-pc
    /usr/share/grub/i386-pc
)

grub_bios_dir=""
for candidate in "${grub_candidates[@]}"; do
    if [ -f "$candidate/moddep.lst" ] && [ -f "$candidate/cdboot.img" ]; then
        grub_bios_dir="$candidate"
        break
    fi
done

[ -n "$grub_bios_dir" ] || die \
    "no i386-pc GRUB module directory found" \
    "  Install grub-pc-bin (or grub2-pc-modules on Fedora) or set GRUB_BIOS_DIR=/path/to/grub/i386-pc."

grub_efi_candidates=()
[ -n "${GRUB_EFI_DIR:-}" ] && grub_efi_candidates+=("$GRUB_EFI_DIR")
grub_efi_candidates+=(
    /usr/lib/grub/x86_64-efi
    /usr/lib/grub2/x86_64-efi
    /usr/local/lib/grub/x86_64-efi
    /usr/share/grub/x86_64-efi
)
grub_efi_dir=""
for candidate in "${grub_efi_candidates[@]}"; do
    if [ -f "$candidate/moddep.lst" ]; then
        grub_efi_dir="$candidate"
        break
    fi
done

[ -n "$grub_efi_dir" ] || die \
    "no x86_64-efi GRUB module directory found" \
    "  Install grub-efi-amd64-bin (or grub2-efi-x64-modules on Fedora) or set GRUB_EFI_DIR=/path/to/grub/x86_64-efi."

[ -f "$template_dir/boot/grub/grub.cfg" ] || die "$template_dir/boot/grub/grub.cfg is missing"

for input in "$kernel" "$disk" ${extended:+"$extended"}; do
    [ -f "$input" ] || die "$input does not exist yet, run the build first"
done

# stage the ISO tree
mkdir -p "$iso_dir/boot/grub" "$iso_dir/EFI/BOOT" dist/x86_64 "$(dirname "$core_img")" \
    "$(dirname "$out_iso")"
cp "$kernel" "$iso_dir/boot/kernel.bin"
cp "$disk"   "$iso_dir/boot/rootfs.img"

# A streamed ISO is identified to the kernel by an id unique to this build:
# grub.cfg passes live=<id>, and the same id is the ISO's volume set
# identifier. The kernel takes the medium whose descriptor carries it, never
# merely the first CD it sees. d-characters only (A-Z, 0-9, _).
cp "$template_dir/boot/grub/grub.cfg" "$iso_dir/boot/grub/grub.cfg"
volset=()
if [ -n "$extended" ]; then
    media_id="${GAIA_MEDIA_ID:-GAIA_$(date -u +%Y%m%d%H%M%S)_$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n' | tr a-f A-F)}"
    case "$media_id" in
        *[!A-Z0-9_]*|"") die "GAIA_MEDIA_ID must be A-Z, 0-9 and _ only: $media_id" ;;
    esac
    cp "$extended" "$iso_dir/boot/extended.img"
    # GRUB's own search for the medium (UEFI starts from its memdisk) keys on
    # a file only this build has, so a second Gaia disc cannot supply the
    # kernel and module while the kernel looks for this one's id.
    : > "$iso_dir/boot/$media_id.id"
    sed -i -e "s|^\([[:space:]]*multiboot2 /boot/kernel.bin\)|\1 live=$media_id|" \
        -e "s|^search --file --set=root /boot/kernel.bin|search --file --set=root /boot/$media_id.id|" \
        "$iso_dir/boot/grub/grub.cfg"
    grep -q "live=$media_id" "$iso_dir/boot/grub/grub.cfg" ||
        die "grub.cfg template has no 'multiboot2 /boot/kernel.bin' line to tag"
    volset=(-volset "$media_id")
    echo "Live media id:     $media_id"
fi

echo "Project directory: $(pwd)"
echo "GRUB BIOS dir:     $grub_bios_dir"
echo "GRUB EFI dir:      $grub_efi_dir"

# Legacy BIOS Eltorito Boot Image
rm -f "$core_img"
"$grub_mkimage" \
    -d "$grub_bios_dir" \
    -O i386-pc \
    -o "$core_img" \
    -p /boot/grub \
    biosdisk iso9660 normal search search_fs_file multiboot2 all_video

[ -s "$core_img" ] || die "grub-mkimage produced an empty BIOS core image"

cat "$grub_bios_dir/cdboot.img" "$core_img" > "$iso_dir/boot/grub/eltorito.img"
rm -f "$core_img"

# BOOTX64.EFI is the removable-media fallback filename mandated by UEFI.
# Embedding grub.cfg lets GRUB start without depending on firmware-specific
# access to the ISO filesystem.  The config then searches for the ISO itself.
"$grub_mkstandalone" \
    -d "$grub_efi_dir" \
    -O x86_64-efi \
    -o "$iso_dir/EFI/BOOT/BOOTX64.EFI" \
    "boot/grub/grub.cfg=$iso_dir/boot/grub/grub.cfg"
ls -lh "$iso_dir/EFI/BOOT/BOOTX64.EFI"
# Pack the loader into an 8 MiB FAT image for the UEFI El Torito entry.  A
# standalone GRUB can exceed the traditional 1.44 MiB floppy image size.
rm -f "$efi_img"
efi_bytes=$(stat -c %s "$iso_dir/EFI/BOOT/BOOTX64.EFI")
efi_mib=$(( (efi_bytes + 1048575) / 1048576 + 4 ))

truncate -s "${efi_mib}M" "$efi_img"
mformat -i "$efi_img" ::
mmd -i "$efi_img" ::/EFI ::/EFI/BOOT
mcopy -i "$efi_img" "$iso_dir/EFI/BOOT/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
cp "$efi_img" "$iso_dir/boot/grub/efi.img"

[ -s "$iso_dir/boot/grub/efi.img" ] || die "empty EFI El Torito image"

# Assemble a hybrid ISO with xorriso. boot_hybrid.img is GRUB's MBR for an
# ISO written raw to a USB stick: --grub2-boot-info patches in where the BIOS
# El Torito core image sits, so BIOS firmware can boot the stick as a hard
# disk (UEFI firmware finds efi.img either way). No partition table is
# written, so Gaia still sees the stick as one whole volume and finds its
# live medium on it (kernel/fs/livemedia.c).
xorriso -as mkisofs \
    "${volset[@]}" \
    --grub2-mbr "$grub_bios_dir/boot_hybrid.img" \
    --grub2-boot-info \
    -b boot/grub/eltorito.img \
    -no-emul-boot \
    -boot-load-size 4 \
    -boot-info-table \
    -eltorito-alt-boot \
    -e boot/grub/efi.img \
    -no-emul-boot \
    -o "$out_iso" \
    "$iso_dir"

size_mib() { echo $(( ($(stat -c %s "$1") + 1048575) / 1048576 )); }
echo "==> Successfully created dual-firmware UEFI/BIOS ISO: $out_iso"
echo "    rootfs module (resident RAM): $(size_mib "$disk") MiB"
[ -n "$extended" ] && echo "    extended image (on medium):  $(size_mib "$extended") MiB"
echo "    ISO total:                    $(size_mib "$out_iso") MiB"
