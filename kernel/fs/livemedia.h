/* kernel/fs/livemedia.h , the extended filesystem of a streamed live boot.
 *
 * A live ISO carries two filesystems. GRUB loads only the small essential one
 * into RAM as the Multiboot2 "rootfs" module; the extended one (toolchain,
 * optional programs, media) stays on the boot medium as /boot/extended.img, a
 * FAT image stored as one contiguous ISO9660 file. After the root is mounted
 * from the module this finds that medium again, now through the kernel's own
 * drivers, and mounts the image read-only in place:
 *
 *   1. The medium is identified, not guessed: grub.cfg passes "live=<id>",
 *      and the ISO's volume set identifier carries the same build-unique id.
 *      Every published volume is checked (optical drives first, then whole
 *      disks, which is where a USB stick written from the ISO would appear),
 *      so a second CD or a stale ISO in another drive is never taken for it.
 *   2. The image is located by walking ISO9660 directory records to
 *      /BOOT/EXTENDED.IMG and published as volume "live0", a slice of the
 *      medium's blocks , a file-backed block device with no copy in memory.
 *   3. FAT mounts it at /live; with no write path it is read-only, and every
 *      read is bounded block I/O through FAT's fixed cache.
 *   4. /live becomes the root's underlay (vfs_set_underlay), so the image's
 *      /system/libexec, /usr/bin/doom.elf, ... appear at their usual paths
 *      next to the RAM root's own files.
 *
 * Nothing here is required to boot: any failure is logged with the reason and
 * the system continues with the essential environment alone.
 *
 * Implementation: kernel/fs/livemedia.c.
 */
#ifndef FS_LIVEMEDIA_H
#define FS_LIVEMEDIA_H

#define LIVEMEDIA_MOUNTPOINT "/live"
#define LIVEMEDIA_ID_MAX 64

/* Find the medium whose ISO9660 volume set identifier is `id` and mount its
 * extended image as the root's underlay. 0 on success, a negative errno
 * otherwise (ENOENT: no such medium attached; ENODEV: medium without an
 * image; EIO: unreadable; others from the mount). Logs either way. */
int livemedia_mount(const char *id);

/* The published name of the volume identified as the boot medium ("cd0",
 * "usb0"), or "" when none was. An ISO9660 medium holds no filesystem the
 * kernel mounts, so the removable-volume pass leaves it alone. */
const char *livemedia_medium(void);

#endif
