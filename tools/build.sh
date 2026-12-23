#!/usr/bin/env bash
# Build Gaia from a native Linux host.
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
export PATH="$HOME/opt/gaia/bin:$PATH"

BUILD_ALL=0
BUILD_DOOM=0
BUILD_NETSURF=0
CLEAN=0
FS=fat
JOBS="${JOBS:-$(nproc)}"

die() {
    printf 'build: %s\n' "$*" >&2
    exit 1
}

for arg in "$@"; do
    [[ "$arg" == *=* ]] || die "expected KEY=VALUE: $arg"
    key="${arg%%=*}"
    value="${arg#*=}"

    [[ -n "$value" ]] || die "missing value for $key"

    case "${key^^}" in
        BUILD_ALL|BUILD_DOOM|BUILD_NETSURF|CLEAN)
            [[ "$value" == 0 || "$value" == 1 ]] ||
                die "$key must be 0 or 1"
            printf -v "${key^^}" '%s' "$value"
            ;;
        FS)
            FS="$value"
            ;;
        *)
            die "unknown argument: $key"
            ;;
    esac
done

case "${FS,,}" in
    fat|fat32) ROOTFS_TYPE=fat ;;
    ext2)      ROOTFS_TYPE=ext2 ;;
    *)         die "unsupported filesystem: $FS (use fat, fat32 or ext2)" ;;
esac

if [[ "$BUILD_ALL" == 1 ]]; then
    BUILD_DOOM=1
    BUILD_NETSURF=1
fi

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "invalid job count: $JOBS"

# Preserve the original batch script's CLEAN semantics: userspace only.
USERSPACE_CLEAN="$CLEAN"

printf '%s\n' \
    "BUILD_DOOM=$BUILD_DOOM" \
    "BUILD_NETSURF=$BUILD_NETSURF" \
    "USERSPACE_CLEAN=$USERSPACE_CLEAN" \
    "ROOTFS_TYPE=$ROOTFS_TYPE"

# exec make -j"$JOBS" build-x86_64 \
#     "BUILD_DOOM=$BUILD_DOOM" \
#     "BUILD_NETSURF=$BUILD_NETSURF" \
#     "USERSPACE_CLEAN=$USERSPACE_CLEAN" \
#     "ROOTFS_TYPE=$ROOTFS_TYPE"

exec make -j"$JOBS" build-x86_64 disk-image \
    BUILD_DOOM="$BUILD_DOOM" \
    BUILD_NETSURF="$BUILD_NETSURF" \
    USERSPACE_CLEAN="$USERSPACE_CLEAN" \
    ROOTFS_TYPE="$ROOTFS_TYPE"
