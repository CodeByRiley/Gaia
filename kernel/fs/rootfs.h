/* kernel/fs/rootfs.h , boot-time root filesystem selection.
 *
 * Implementation: kernel/fs/rootfs.c.
 */
#ifndef KERNEL_ROOTFS_H
#define KERNEL_ROOTFS_H

#include <utilities/types.h>

/* Register the filesystem types, then mount a root at "/" and attach USB
 * volumes underneath it. In order: the volume named by "root=<volume>" on the
 * kernel command line ("root=ahci0p2"), honoured as given; the first fixed
 * volume holding a Gaia installation; the Multiboot2 "rootfs" module if it
 * holds one. An EFI System Partition is never chosen, and a volume that mounts
 * but holds no installation is released rather than kept as a fallback.
 * A ramdisk root then gets the live medium's extended image layered under it
 * (best effort); any other root releases the module's frames.
 * Returns 0 once "/" is mounted, -1 when no viable root exists anywhere ,
 * which the caller should treat as fatal, since nothing else can start. */
int rootfs_mount(u64 mb2_addr);

#endif
