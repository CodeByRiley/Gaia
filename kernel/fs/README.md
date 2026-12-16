# Filesystem layout

The VFS owns names and open-file lifetime. FAT and ext2 own disk layout.
This follows the object separation in the [Linux VFS](https://www.kernel.org/doc/html/latest/filesystems/vfs.html),
without importing its caches, locking machinery or full POSIX feature set.

## Where code belongs

| File | Responsibility |
| --- | --- |
| `vfs/vfs.h` | Caller API, backend contracts and object definitions |
| `vfs/internal.h` | Shared declarations used only inside the VFS |
| `vfs/vfs.c` | Filesystem registration, mounts and live inode references |
| `vfs/namei.c` | Component lookup, parent traversal, stat and name mutations |
| `vfs/file.c` | Open/close, byte I/O and directory enumeration |
| `vfs/lock.c`, `vfs/lock.h` | Sleeping FIFO gate and shared scope guard |
| `stdio.c` | Kernel `FILE *` API over the VFS |
| `fat/fat.c` | Legacy FAT path API and shared component mutations |
| `fat/fat_mount.c` | Volume validation, geometry, cluster chains and persistence |
| `fat/fat_file.c` | File transfer, cursor movement and truncation |
| `fat/fat_directory.c` | Directory cursors, entries and slot allocation |
| `fat/fat_name.c` | Long-name encoding and DOS 8.3 aliases |
| `fat/fat_vfs.c` | Translate FAT entries to VFS objects |
| `fat/fat_internal.h` | Shared FAT layouts, constants and helper declarations |
| `fat/fat_block.c` | Bounded sector cache, memory-backed device, volume lifetime |
| `ext2/ext2_mount.c` | Superblock, feature and geometry validation |
| `ext2/ext2_io.c` | Device-backed cache, dirty-block writeback and barriers |
| `ext2/ext2_inode.c` | Inodes, block allocation and indirect blocks |
| `ext2/ext2_dir.c` | Directory entries and component lookup |
| `ext2/ext2_file.c` | Sparse file data transfers |
| `ext2/ext2_vfs.c` | Translate ext2 inodes to VFS objects |

FAT16 and FAT32 use the same directory algorithms. Their differences are
geometry and cluster encoding, so there are no duplicated format operation
tables or one-function selector files. Shared logic uses ordinary functions;
macros cover constants, on-disk layouts and the VFS scope guard.

## Objects and ownership

- A **filesystem type** describes how to mount a format. Registration borrows
  its static descriptor.
- A **superblock** owns a mounted instance's backend state and root inode
  reference. RAM images remain caller-owned; device mounts own their cache.
- An **inode** identifies an object within that superblock. Live references
  to the same inode number share one object. Backend metadata is not copied
  into each open handle: ext2 borrows it from its image, FAT rereads the
  directory entry through its sector cache on each operation.
- A **dentry** temporarily associates a path component with an inode and its
  parent. The lookup chain is released after each operation; no name cache
  needs invalidating on create/remove.
- A **file** owns an inode reference and an independent position. Closing it
  releases backend per-open state and the reference. Do not shallow-copy an
  open `vfs_file` or open over one without closing it first.

For `/mnt/docs/note`, the VFS walks each component, enters the mount at
`/mnt`, then calls the mounted backend's `lookup(directory, name)`.
Backends never receive the entire path. `..` follows the lookup chain, so
`/mnt/..` returns to the containing filesystem. Missing components and
non-directories are checked before interpreting subsequent `..` components.

`lookup` and `create` return one owned inode reference on success and none
on failure. Use `vfs_inode_get` to share identity, and `vfs_inode_put` to drop
ownership. `open` may allocate per-open state; `release` must accept partial
initialization. Failed mount setup calls `unmount`, which must likewise
accept partial state. Unmount releases the root before backend state.

## Serialization

Every public VFS operation takes one non-recursive sleeping gate. It covers
mount publication, lookup, inode references, file offsets, backend mutations,
sync, close and unmount. Backend callbacks and inode-reference helpers run
with the gate already held; they must not re-enter the public API. Private
`*_locked` helpers handle nested work. `VFS_GUARD()` releases on every return,
including allocation and I/O errors.

This gate targets the existing **BSP-only, cooperative kernel scheduler**.
Bootstrap calls are allowed; IRQ callbacks and AP calls panic. Contenders
park on a FIFO queue and ownership is handed directly to the next task.
Only queue changes briefly disable interrupts; disk operations retain the
caller's interrupt state. This is not an SMP mutex or kernel-preemption support.

Lock order is VFS, then backend, then transport. Never enter the VFS while
holding a transport lock or another lock needed by the current VFS owner.
One slow operation blocks all filesystem callers, including other mounts;
there is no priority inheritance. Per-volume/inode locks can come later,
once their lifetime and lock-order rules are justified by workloads.

A task is marked `vfs_active` before it queues, until it unlocks. Killing
such a task returns failure (retry later), protecting its stack, descriptors
and buffers. Reaping claims a zombie before closing its descriptors because
close may now sleep; the idle task never performs this blocking cleanup.

Callers must still own their handle/buffer storage until calls return. Do
not free a shared `FILE *` while another task uses it. Separate seek/write
calls are not atomic; `vfs_append` refreshes EOF and writes under one gate,
and kernel stdio append uses it. Directory iteration across several calls
is not a snapshot of concurrent namespace changes.

## Scope and deliberate limits

- Public syscall/stdio entry points and return conventions are unchanged:
  integer operations return `0/-1`, transfers return bytes, directory
  iteration returns positive/zero/negative. Paths are absolute, slash-separated and bounded
  by `VFS_PATH_MAX`. FAT's legacy direct API retains DOS path parsing for
  its existing tests; the VFS does not use that parser.
- Mount names are case-sensitive, even on FAT. Repeated/trailing slashes
  are normalized; dot components in mount names are rejected. Existing Gaia
  synthetic mountpoints are supported without requiring a disk entry there;
  ancestor components must still resolve when the mount is accessed.
- FAT geometry, transport, cache and persistence state live in one
  `fat_volume` record per mount, owned by its superblock; any number of FAT
  and ext2 volumes can be mounted at once. The legacy direct FAT API acts on
  a separate volume of its own opened by `fat_init`, never on a VFS mount.
  Two mounts over the SAME image or device are not coherent with each other;
  nothing should mount one volume twice.
- File `size/type/attributes` fields are compatibility snapshots.
  `vfs_file_stat` refreshes them. FAT inode identity comes from the directory
  entry's byte offset on the volume, not its changing first cluster.
- Removing an open file/directory is rejected; Linux-style deferred deletion
  needs orphan-storage support first. Unmount rejects live handles and child
  mounts. Close/unmount before freeing images.
- Calls are serialized, not parallel across mounts. There is no dentry cache,
  page cache, symlink/rename API, new permission
  enforcement. FAT seek still clamps at EOF; ext2 supports sparse seeks.

## Persistent storage

`drivers/storage/block.h` is the common 512-byte sector interface. A transport
supplies read, write, flush and capacity; callers supply ordinary virtual
buffers. AHCI uses one low physical bounce page, so heap/stack buffers do not
need to be contiguous or DMA-addressable.

Both filesystems mount through that interface, so either can be read from
either transport. `fs/rootfs.c` is the boot-time search that pairs them up: it
walks the transports the drivers discovered and offers each volume to each
registered filesystem until one recognises it, then attaches USB volumes under
the root it found. Adding a filesystem to that search is one table row. The AHCI command builder is shared
by reads, writes, IDENTIFY and FLUSH CACHE EXT. Failed commands disable the
port and stop DMA before releasing buffers; recovery currently needs reboot.

`ext2_mount_device(path, device)` copies a raw volume into an owned cache
(currently capped at 128 MiB). The transport context must outlive the mount.
Existing pointer-based inode/directory algorithms continue to work, while a
dirty bitmap writes only changed blocks. This was chosen over a full page
cache to avoid changing every disk algorithm at once; larger disks need a
bounded block cache next, not a larger arbitrary allocation limit.

FAT never holds its volume in memory. Every structure , boot sector, FAT
entries, directory entries, file data , is reached through bounded byte
reads and writes in `fat/fat_block.c`. Pieces smaller than a device sector go
through a per-volume LRU cache of 16 aligned 4 KiB chunks (64 KiB, fixed at
mount); whole uncached sectors move directly between the device and the
caller's buffer. Mounting reads one sector and allocates ~66 KiB whatever the
volume's size, so a FAT32 volume far larger than RAM mounts and works. A RAM
image (the Multiboot root module, test images) is wrapped in a memory-backed
`block_device` over the caller's bytes and runs the same code, uncopied.

The VFS rebuilds a FAT cursor on every read, so each volume also remembers
where up to 8 recent transfers stood in their cluster chains (`fat_chain_hint`
in `fat/fat_internal.h`). A seek resumes from the nearest one instead of
walking the chain from its first cluster, so reading a file front to back
moves each byte once rather than re-reading the FAT on every call. Any FAT
entry write clears the table. `make test-fat-block` checks the device traffic
of a sequential read against the file's size.

A device failure partway through a read returns the bytes read so far; the
backend records `-EIO` in `vfs_file.error`, and `read`/`pread` return it on
the next call instead of a false end of file (FAT sets it; ext2 does not yet).

FAT is **write-through**: each write reaches the device before it returns, so
the cache is never ahead of the disk, eviction never writes, and a machine that
dies without syncing loses nothing already written. Sync is a device flush plus
the FAT32 FSInfo hint (marked unknown on the first allocation change after a
sync, rewritten exactly at sync). A refused write invalidates the cached copy,
fails the operation and refuses further writes until a sync has reported the
failure; that sync returns an error, and the volume then accepts writes again,
so unmount is not pinned forever by one bad write. Allocation starts at a
next-free hint; the free count is computed by the first `statfs` and tracked
from then on.

ext2 mutations synchronously persist an unclean superblock and flush it, write the
changed blocks and flush, then persist the clean superblock and flush again.
This is **not journaling**: an interrupted update needs external `e2fsck`.
Unclean device volumes are refused. An I/O failure preserves dirty blocks
and blocks new mutations; explicit `vfs_file_sync`, `vfs_sync_all` or unmount
can retry. A failed operation may already have changed the cache/disk, so it
does not promise rollback. Shutdown/reboot refuse to proceed after sync fails.
Only the primary superblock/group descriptors are maintained, not backups.

Ext2 accepts 1/2/4 KiB blocks, direct/single/double/triple-indirect storage,
and files with 32-bit sizes. Journals, unsupported incompatible/read-only
features, extended-attribute inodes, indexed directories, special inode flags,
symlinks and files above 4 GiB are not supported. Unsupported inodes are
refused rather than exposed as ordinary writable files. Use disposable images
until wider corruption/fault and hardware testing is available.

## Live media and the root underlay

A live boot splits the system in two. GRUB loads only the essential image
(`/boot/rootfs.img`, the Multiboot2 "rootfs" module: shell, heimdall, netd,
storage tools, config, fonts, icons, wallpaper) into RAM. Everything else
(GCC, binutils, headers, libraries, games, music, late firmware) is in
`/boot/extended.img`, a FAT image that stays on the boot medium and is read on
demand. It is never a Multiboot2 module.

`livemedia.c` finds that medium after the GRUB handoff. `build_iso.sh` stamps
each streamed ISO with a fresh id (`GAIA_<UTC time>_<8 hex>`), written both as
the ISO volume set identifier and as `live=<id>` on the kernel command line;
GRUB's UEFI `search` uses a marker file of the same name. The kernel checks
optical drives first, then whole unpartitioned disks (a USB stick with the
hybrid ISO written raw), reads each one's primary volume descriptor, and
takes the first whose volume set matches. "The first CD" is never assumed, so
a second Gaia disc in another drive is ignored. It then walks ISO9660
directory records to `/BOOT/EXTENDED.IMG` (a single extent, so at most
4 GiB; no Rock Ridge, no Joliet needed) and publishes that extent as block
device `live0`. That is a slice of the medium, flagged as a partition so the
root search never offers it. FAT mounts it read-only at `/live`, through the
same bounded 64 KiB cache as any other volume, and `vfs_set_underlay` layers
it under `/`.

The underlay is a lower layer for misses on the root mount, not an overlay
filesystem:

- Lookup tries the root volume first; a miss retries the same absolute path
  on the lower mount. So `/system/bin/gcc` and `/usr/bin/doom` resolve with
  every path unchanged, and mixed directories such as `/system/bin` keep the
  essential binaries from RAM while gaining the rest from the disc.
- Listings merge: the upper entries, then lower entries the upper does not
  have, then mount children. Upper names win.
- The lower side is read-only. Creating or removing a name that only the
  lower layer has returns `EROFS`; `mkdir` over a lower directory returns
  `EEXIST`. New files in a merged directory go to the upper (RAM) volume.
  There is no copy-up and no whiteouts, and no rename yet anyway.
- Only the root mount has an underlay. Unmounting either layer removes it.

A volume whose block device has no `write` (an optical slice) mounts with
read-only operation tables, so every mutating VFS call gets `EROFS`, and
`open` refuses write access or `O_TRUNC` with `EROFS` before touching it.
`statfs` reports no free space without scanning the FAT.

Optical drives are reached through `drivers/storage/optical.c`, which turns
ATAPI PACKET commands (from AHCI's ATAPI path, or from `ide.c` for the
legacy PCI IDE controllers that QEMU's `-cdrom` and VirtualBox use) into a
512-byte block device. Reads are served from a fixed 32 KiB read-ahead
window per drive. A UNIT ATTENTION or NOT READY/medium-absent sense after
open detaches the drive for good, so an ejected or swapped disc fails reads
with `EIO` and the essential environment stays up.

When an installed FAT or ext2 volume wins the root search, none of this
happens: the module's frames are returned to the PMM instead.

## USB mass storage

The existing `drivers/usb/storage` files have separate responsibilities:

- `bot.c`: CBW/data/CSW framing, tags, lengths, stalls and reset recovery.
- `scsi.c`: inquiry, readiness, capacity, sector reads/writes and cache flush.
- `usb_storage.c`: descriptor validation and the discovered-disk registry.
- `usb_storage.h`: their shared types and the small control/bulk HCD contract.

EHCI supplies synchronous bulk transfers using its existing DMA arena. The
asynchronous schedule is stopped before recycling descriptors; a lock protects
that arena. BOT separately serializes entire commands. No transfer is replayed
automatically after a transport failure. A disconnect permanently invalidates
that device context, preventing a stale mount from writing to a replacement.
Cached reads can still return old data after unplugging; this is not hotplug.

Boot-attached high-speed EHCI SCSI/BOT disks with 512-byte sectors are supported,
one interface and LUN 0 per device, up to eight devices. Raw ext2 and FAT
volumes both mount at `/usb0` etc, because a USB disk is a `block_device` like
any other. There is still no MBR/GPT partition scan, hub support, hotplug
enumeration, xHCI, UAS, READ CAPACITY(16), or non-512-byte sectors, so a stick
with a partition table still will not mount: the filesystem has to start at
LBA 0.

## Verification and extension

`make test-fat-block` (Linux/WSL) formats FAT16/FAT32 volumes of several
geometries with `mkfs.fat` , 512 B to 4 KiB sectors, 512 B to 32 KiB clusters,
one or two FATs, 64 MiB to 2 TB as sparse files , runs a reference-model
workload over each with a second volume mounted alongside, prints the heap a
mount takes, and checks every volume with `fsck.fat`. It also runs the kernel
heap rollback test.

Run `make test-fs` for the VFS allocation-failure tests, FAT16/32 tests,
ext2 tests, stdio tests, serialization tests and a read-only `e2fsck` of the
mutated ext2 image. `fat_device_test` covers the device-backed FAT path against
a fake transport: one-sector mounts, write-through, failed writes and their
reporting through sync. Host filesystem tests require pthreads. The serialization
test runs the real gate and ext2 with a pthread IRQ/scheduler adapter: eight
workers mutate namespaces, append through independent handles and write a
shared cursor. A deterministic queue checks read/close/unmount ordering;
subprocess checks require recursion, unlocked helpers and IRQ/AP entry to
panic. The adapter asserts waiter pinning and bounds waits to ten seconds.
These host tests do not emulate kernel context switches or kill/reap races;
QEMU persistence/system-stress tests provide complementary integration checks.
`tests/vfs_backend_checks.h` runs the same object/lifetime contract against
all three disk layouts. `make kernel` checks kernel integration.

`make test-storage` adds BOT/SCSI wire-protocol and error-recovery tests.
The ext2 device test verifies persistence through fresh mounts, sparse indirect
blocks and write/flush failures. With the ISO and fixtures built, run
`python tests/storage_persistence_test.py --transport ahci` and repeat with
`--transport usb`. These copy generated images to disposable `build/tests`
disks, write a file, restart QEMU completely and read it back. Run `e2fsck -fn`
on `build/tests/ahci-persistence.img` and `usb-persistence.img` afterward.
`python tests/ehci_test.py` checks existing control/periodic HID transfers.

To add a filesystem, implement component-based inode operations and file
operations, supply a root inode from its mount hook, then register its type,
and add it to the table in `fs/rootfs.c` if it should be considered at boot.
Do not add another pathname walker or change syscall callers.

`kernel/fs_old` is an untouched migration reference, excluded from the
kernel build and generated editor compilation database.
