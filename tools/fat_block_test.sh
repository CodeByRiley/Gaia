#!/usr/bin/env bash
# tools/fat_block_test.sh -- FAT block I/O against real mkfs.fat volumes.
#
# Builds tests/fat_block_test.c natively (Linux/WSL), formats one volume per
# geometry with mkfs.fat, runs the reference-model workload over it with a
# second volume mounted alongside, and has fsck.fat check both afterwards.
# The volumes are sparse files, so the 128 GiB and 2 TB cases cost a few MiB
# of disk; the test itself reports the heap a mount takes, which must not
# grow with volume size.
#
# Also builds and runs tests/heap_test.c (kernel heap rollback), which needs
# Linux mmap semantics.
#
# Work files go to $FAT_TEST_DIR (default /tmp/gaia-fat-test), which must be on
# a filesystem with sparse-file support -- not a Windows drive under WSL.
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"
work="${FAT_TEST_DIR:-/tmp/gaia-fat-test}"
mkdir -p "$work"
cd "$repo"

fat_srcs="kernel/fs/fat/fat.c kernel/fs/fat/fat_mount.c kernel/fs/fat/fat_file.c
  kernel/fs/fat/fat_name.c kernel/fs/fat/fat_directory.c kernel/fs/fat/fat_vfs.c
  kernel/fs/fat/fat_block.c kernel/fs/vfs/vfs.c kernel/fs/vfs/namei.c
  kernel/fs/vfs/file.c kernel/fs/vfs/lock.c tests/vfs_lock_host.c"
# shellcheck disable=SC2086
gcc -std=c11 -O2 -Wall -Wextra -Werror -DVFS_HOST_TEST -pthread -idirafter kernel \
  tests/fat_block_test.c $fat_srcs -o "$work/fat_block_test"
gcc -std=c11 -O2 -Wall -Wextra -Werror -idirafter kernel \
  -DHEAP_BASE=0x100000000000ULL -DLARGE_ALLOC_VBASE=0x100100000000ULL \
  tests/heap_test.c kernel/memory/heap.c -o "$work/heap_test"

"$work/heap_test"

failed=0
run() { # name size mkfs-args...
  local name=$1 size=$2
  shift 2
  local img="$work/$name.img" second="$work/$name-2.img"
  rm -f "$img" "$second"
  truncate -s "$size" "$img"
  mkfs.fat "$@" "$img" >/dev/null
  cp --sparse=always "$img" "$second"
  echo "=== $name ($size, mkfs.fat $*)"
  "$work/fat_block_test" "$img" "$second" || failed=1
  for volume in "$img" "$second"; do
    if ! fsck.fat -n "$volume" >"$volume.fsck" 2>&1; then
      echo "fsck.fat failed on $volume:"
      cat "$volume.fsck"
      failed=1
    fi
  done
  rm -f "$img" "$second"
}

run fat16-2k 64M -F 16
run fat16-2fat-32k 128M -F 16 -f 2 -s 64
run fat16-2k-sectors 200M -F 16 -S 2048 -s 2
run fat32-512b-clusters 300M -F 32 -s 1
run fat32 512M -F 32
run fat32-4k-sectors 1G -F 32 -S 4096 -s 1
run fat32-8g 8G -F 32
run fat32-128g 128G -F 32
run fat32-2t 2000G -F 32 -s 64

if [ "$failed" -ne 0 ]; then
  echo "fat_block_test.sh: FAILED"
  exit 1
fi
echo "fat_block_test.sh: all volumes passed and fsck clean"
