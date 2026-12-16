/* kernel/fs/rootfs.c , publishing storage volumes and mounting a root.
 *
 * Boot storage happens in two steps. First every transport the drivers found
 * is opened, scanned for a partition table, and published under a name
 * (kernel/drivers/storage/blockdev.h), so that a volume is addressable for the
 * rest of the machine's life , that is what SYS_MOUNT resolves its `source`
 * against. Then a root is chosen by walking those published volumes and
 * offering each to the VFS until some filesystem claims it.
 *
 * Priority, highest first:
 *
 *   1. "root=<volume>" on the kernel command line mounts that published
 *      volume by name ("root=ahci0p2"). It is the escape hatch for a disk this
 *      file guesses wrong about, so it is honoured even when the volume
 *      carries no installation: whoever typed it knows something the search
 *      does not. A name that resolves to nothing falls back to the search.
 *   2. The first physical volume, in publication order (port order, each
 *      disk's partitions right behind it), that mounts AND holds a Gaia
 *      installation, so a machine with an installed disk boots from it rather
 *      than from the image GRUB happened to load.
 *   3. The Multiboot2 "rootfs" module, if it holds an installation.
 *   4. Nothing: rootfs_mount fails and the caller reports it.
 *
 * Which filesystem wins a given volume is decided by registration order in
 * rootfs_mount, since vfs_attach_auto tries them in that order: ext2 first
 * because it validates a superblock, FAT second because it accepts anything
 * with a plausible BPB.
 *
 * Three kinds of volume are never root candidates. A PARTITIONED disk holds a
 * table rather than a filesystem, so its slices are tried instead of it. A
 * REMOVABLE one is mounted underneath the root instead, because its synthetic
 * mountpoint needs a root to exist first (optical drives are left alone:
 * the live medium is reached through livemedia, never mounted as /usbN). An ESP holds a bootloader, and is
 * skipped because it mounts perfectly and then has nothing to run.
 *
 * Mounting is not proof of a root: an ESP mislabelled 0x0C, a freshly
 * formatted data disk, or any other FAT volume published ahead of the system
 * one mounts just as cleanly. A mountable volume without an installation is
 * therefore never kept as a fallback ahead of the ramdisk , an empty FAT32
 * drive used to win over a perfectly good ISO that way. It is unmounted and
 * the search goes on.
 *
 * A filesystem that fails to mount must leave nothing behind, so a failed
 * attempt is simply followed by the next candidate. Adapters are NOT closed
 * when nothing claims their volume: an unmounted disk is still a mountable
 * one, and the adapter has to stay alive for a later mount to borrow. The
 * standing cost is one bounce frame per live SATA port.
 *
 * What happens to the "rootfs" module afterwards depends on who won. When
 * the ramdisk is root, the system is running live: livemedia_mount() looks
 * for the boot medium named by "live=<id>" on the command line and layers its
 * read-only /boot/extended.img under "/" (kernel/fs/livemedia.c), so the
 * toolchain, games and other bulk content are streamed from the disc instead
 * of sitting in RAM. Any failure there is logged and the essential
 * environment carries on. When an installed volume is root, the module is
 * never touched again and its frames go back to the PMM (reclaim_ramdisk).
 *
 * Implementation of the mount contracts themselves lives with each backend;
 * see kernel/fs/README.md.
 */
#include "drivers/storage/discovery.h"
#include <boot/multiboot2.h>
#include <drivers/storage/ahci.h>
#include <drivers/storage/ahci_block.h>
#include <drivers/storage/block.h>
#include <drivers/storage/blockdev.h>
#include <drivers/storage/partition.h>
#include <drivers/usb/storage/usb_storage.h>
#include <fs/ext2/ext2.h>
#include <fs/fat/fat_vfs.h>
#include <fs/livemedia.h>
#include <fs/rootfs.h>
#include <fs/vfs/vfs.h>
#include <memory/hhdm.h>
#include <memory/pmm.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

/* Mount and say what it cost. The frame count is the PMM's view, so it
 * covers the backend's own allocations and any heap growth they caused; it is
 * what shows a mount scaling with volume size rather than with its needs. */
static int mount_any_fs(const char *path, const struct block_device *device, const char *source) {
  const char *fstype = 0;
  u64 frames_before  = pmm_used_frames();
  int result         = vfs_attach_auto(path, (void *)device, &fstype);
  u64 frames_after   = pmm_used_frames();
  if (result != 0) {
    log_write_string("rootfs: cannot mount", source, FILESYS, LOG_WARN);
    log_write_string("rootfs: mount reason", kernel_errno_string(result), FILESYS, LOG_WARN);
    return result;
  }
  log_write_fmt(FILESYS,
                LOG_INFO,
                "rootfs: %s mounted from %s at %s (%u KiB, %u MiB volume, %u MiB free RAM)",
                fstype,
                source,
                path,
                (unsigned)(frames_after > frames_before ? (frames_after - frames_before) * 4 : 0),
                (unsigned)(device->sectors / 2048),
                (unsigned)(pmm_free_frames() / 256));
  return 0;
}

/* An adapter must outlive every mount using it, so the pool is static rather
 * than a stack record handed to a filesystem and then dropped. Indexed by port
 * so a published name says which port it came from; a zero controller marks a
 * slot that never opened. */
// static struct ahci_block_device ahci_disks[AHCI_MAX_PORTS];

static void name_with_unit(char *out, const char *prefix, unsigned unit) {
  usize at = 0;
  while (prefix[at]) {
    out[at] = prefix[at];
    at++;
  }
  if (unit >= 10)
    out[at++] = (char)('0' + unit / 10);
  out[at++] = (char)('0' + unit % 10);
  out[at]   = 0;
}

/* Publish one whole disk, then whatever its partition table describes. The
 * disk is named first so it keeps the lower index, and marked PARTITIONED
 * afterwards because whether it holds a table is only known once it is read. */
static void publish_disk(const struct block_device *device, const char *name, u32 flags) {
  int result = blockdev_register(name, device, 0, flags);
  if (result != 0) {
    log_write_string("rootfs: could not publish", name, FILESYS, LOG_WARN);
    log_write_string("rootfs: publish reason", kernel_errno_string(result), FILESYS, LOG_WARN);
    return;
  }
  if (partition_scan(device, name, flags) > 0)
    blockdev_set_flags(name, BLOCKDEV_PARTITIONED);
}

/* Open every SATA port that answers and publish it. Ports are probed in order
 * and named by port number rather than by discovery rank, so a disk keeps the
 * same name when an earlier port is empty. */
static void publish_ahci(void) {
  if (!g_ahci_dev)
    return;

  for (int port = 0; port < AHCI_MAX_PORTS; port++)
    storage_publish_ahci_port(g_ahci_dev, port);
}

static void publish_usb(void) {
  for (usize i = 0; i < usb_storage_count(); i++)
    storage_publish_usb(i);
}
/* What makes a volume a Gaia installation: the programs init_task_entry
 * starts, present as ELF executables. Directory names alone are not enough ,
 * create_disk.sh makes /system/bin whether or not anything is installed into
 * it , and a root that has the directories but not the programs boots into a
 * shell loop that can never start a shell. Either program is enough; init
 * runs the other only if it exists. */
static const char *const root_programs[] = {"/system/bin/sh.elf", "/system/bin/heimdall.elf"};

static int is_elf_program(const char *path) {
  struct vfs_stat entry;
  if (vfs_stat(path, &entry) != 0 || entry.type != VFS_NODE_FILE || entry.size < 64)
    return 0;
  struct vfs_file file = {0};
  if (vfs_open(path, &file) != 0)
    return 0;
  unsigned char magic[4] = {0};
  size_t got             = vfs_read(&file, magic, sizeof(magic));
  vfs_close(&file);
  return got == sizeof(magic) && magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' &&
         magic[3] == 'F';
}

static int holds_installation(void) {
  for (usize i = 0; i < sizeof(root_programs) / sizeof(root_programs[0]); i++)
    if (is_elf_program(root_programs[i]))
      return 1;
  return 0;
}

/* Release a rejected candidate. Nothing has opened a file on it, so this can
 * only fail when the backend's final sync does; FAT reports a failed write
 * once and then lets go, so a second attempt covers that. A volume that still
 * will not let go is reported and left as the root: there is no way to put
 * anything else at "/" while it is there. */
static int release_candidate(const char *path, const char *name) {
  int result = vfs_unmount(path);
  if (result != 0)
    result = vfs_unmount(path);
  if (result != 0) {
    log_write_string("rootfs: rejected volume will not unmount", name, FILESYS, LOG_ERROR);
    log_write_string("rootfs: unmount reason", kernel_errno_string(result), FILESYS, LOG_ERROR);
  }
  return result;
}

/* Offer every fixed volume to the VFS in publication order. The registry is
 * append-only, so stopping at the first gap sees all of them. 0 with a root
 * mounted, -1 with nothing mounted at `path`. */
static int mount_root(const char *path) {
  struct blockdev_info info;

  for (usize i = 0; blockdev_describe(i, &info) == 0; i++) {
    if (info.flags & (BLOCKDEV_PARTITIONED | BLOCKDEV_REMOVABLE))
      continue;
    if (info.flags & BLOCKDEV_ESP) {
      log_write_string("rootfs: skipping EFI system partition", info.name, FILESYS, LOG_INFO);
      continue;
    }
    struct block_device device;
    if (blockdev_lookup(info.name, &device) != 0)
      continue;
    if (mount_any_fs(path, &device, info.name) != 0)
      continue;
    if (holds_installation())
      return 0;

    log_write_string("rootfs: no Gaia installation (no /system/bin/sh.elf or heimdall.elf) on",
                     info.name,
                     FILESYS,
                     LOG_WARN);
    if (release_candidate(path, info.name) != 0)
      return 0;
  }
  return -1;
}

/* The value of `key` in a space-separated command line, or NULL. Matching
 * only at a word boundary keeps "root=" from being found inside a longer
 * option that happens to end with it. */
static const char *find_option(const char *cmdline, const char *key) {
  usize length = strlen(key);
  for (const char *at = cmdline; *at; at++)
    if ((at == cmdline || at[-1] == ' ') && !strncmp(at, key, length))
      return at + length;
  return 0;
}

static int root_from_cmdline(const char *path, u64 mb2_addr) {
  const char *cmdline = mb2_boot_cmdline(mb2_addr);
  if (!cmdline)
    return -1;
  const char *value = find_option(cmdline, "root=");
  if (!value)
    return -1;

  char name[BLOCKDEV_NAME_MAX];
  usize at = 0;
  while (value[at] && value[at] != ' ') {
    if (at + 1 >= sizeof(name)) {
      log_write("rootfs: root= names too long a volume", FILESYS, LOG_ERROR);
      return -1;
    }
    name[at] = value[at];
    at++;
  }
  name[at] = 0;
  if (at == 0) {
    log_write("rootfs: root= names no volume", FILESYS, LOG_ERROR);
    return -1;
  }

  struct block_device device;
  if (blockdev_lookup(name, &device) != 0) {
    log_write_string("rootfs: root= names an unpublished volume", name, FILESYS, LOG_ERROR);
    return -1;
  }
  if (mount_any_fs(path, &device, name) != 0)
    return -1;
  if (!holds_installation())
    log_write_string("rootfs: root= volume has no Gaia installation", name, FILESYS, LOG_WARN);
  log_write_string("rootfs: root taken from the command line", name, FILESYS, LOG_INFO);
  return 0;
}

/* Whether "/" is the ramdisk module. While it is, the module's frames are the
 * filesystem; once a disk is root instead, nothing reads them again. */
static int ramdisk_is_root;

static int mount_from_ramdisk(const char *path, u64 mb2_addr) {
  struct MB2_TAG_MODULE *module = mb2_find_module(mb2_addr, "rootfs");
  if (!module) {
    /* Distinct from "the module would not mount": GRUB never handed one
     * over, which is a boot configuration problem and not a disk one. */
    log_write("rootfs: no Multiboot2 module named rootfs", FILESYS, LOG_ERROR);
    return -1;
  }
  const char *fstype = 0;
  u64 frames_before  = pmm_used_frames();
  int result         = vfs_mount_auto(
      path, phys_to_virt(module->mod_start), module->mod_end - module->mod_start, &fstype);
  u64 frames_after   = pmm_used_frames();
  if (result != 0) {
    log_write("rootfs: could not mount ramdisk module", FILESYS, LOG_ERROR);
    log_write_string(
        "rootfs: ramdisk mount reason", kernel_errno_string(result), FILESYS, LOG_ERROR);
    return result;
  }
  log_write_string("rootfs: mounted from Multiboot2 ramdisk module",
                   fstype ? fstype : "unknown",
                   FILESYS,
                   LOG_INFO);
  log_write_fmt(FILESYS,
                LOG_INFO,
                "rootfs: ramdisk mount cost %u KiB for a %u KiB module (not copied)",
                (unsigned)(frames_after > frames_before ? (frames_after - frames_before) * 4 : 0),
                (unsigned)((module->mod_end - module->mod_start) / 1024));
  ramdisk_is_root = 1;
  if (holds_installation())
    return 0;
  log_write("rootfs: ramdisk module holds no Gaia installation", FILESYS, LOG_ERROR);
  if (release_candidate(path, "ramdisk") != 0)
    return 0;
  ramdisk_is_root = 0;
  return -1;
}

/* Booted from a disk, the "rootfs" module is dead weight: GRUB loaded it, the
 * PMM reserved it, and no mount refers to it, since only mount_from_ramdisk
 * ever mounts it and that either did not run or let go again. Hand its frames
 * back. A machine booted with the full monolithic image gets hundreds of MiB
 * back here. */
static void reclaim_ramdisk(u64 mb2_addr) {
  struct MB2_TAG_MODULE *module = mb2_find_module(mb2_addr, "rootfs");
  if (!module || ramdisk_is_root)
    return;
  u64 frames = pmm_release_region(module->mod_start, module->mod_end - module->mod_start);
  log_write_fmt(FILESYS, LOG_INFO,
                "rootfs: unused ramdisk module released, %u KiB returned (%u MiB free RAM)",
                (unsigned)(frames * 4), (unsigned)(pmm_free_frames() / 256));
}

/* A live boot names its medium with "live=<id>" (see livemedia.h). Without
 * it there is nothing to stream: an installed system, or a minimal ISO. */
static void mount_live_extension(u64 mb2_addr) {
  const char *cmdline = mb2_boot_cmdline(mb2_addr);
  const char *value   = cmdline ? find_option(cmdline, "live=") : 0;
  if (!value) {
    log_write("live: no live= on the command line, essential environment only", FILESYS,
              LOG_INFO);
    return;
  }
  char id[LIVEMEDIA_ID_MAX];
  usize at = 0;
  while (value[at] && value[at] != ' ' && at + 1 < sizeof(id)) {
    id[at] = value[at];
    at++;
  }
  id[at] = 0;
  if (livemedia_mount(id) != 0)
    log_write("live: continuing with the essential environment only", FILESYS, LOG_WARN);
}

/* Removable volumes are extra mounts, not root candidates: they are attached
 * only once a root exists, because their synthetic mountpoints need one. Each
 * mountable volume takes the next /usbN, so a stick with two partitions lands
 * on /usb0 and /usb1 rather than fighting over one name. */
static void mount_removable_volumes(void) {
  struct blockdev_info info;
  unsigned unit = 0;
  for (usize i = 0; blockdev_describe(i, &info) == 0; i++) {
    if (!(info.flags & BLOCKDEV_REMOVABLE) ||
        (info.flags & (BLOCKDEV_PARTITIONED | BLOCKDEV_OPTICAL)) ||
        !strcmp(info.name, livemedia_medium()))
      continue;
    struct block_device device;
    if (blockdev_lookup(info.name, &device) != 0)
      continue;
    char path[] = "/usb0";
    path[4]     = (char)('0' + unit);
    if (mount_any_fs(path, &device, info.name) != 0) {
      log_write_string("rootfs: no supported volume on", info.name, FILESYS, LOG_WARN);
      continue;
    }
    if (++unit > 9)
      break;
  }
}

int rootfs_mount(u64 mb2_addr) {
  vfs_init();
  ext2_vfs_register();
  fat_vfs_register();

  publish_ahci();
  publish_usb();

  if (root_from_cmdline("/", mb2_addr) != 0 && mount_root("/") != 0) {
    log_write("rootfs: no installed disk volume, trying ramdisk", FILESYS, LOG_WARN);
    if (mount_from_ramdisk("/", mb2_addr) != 0) {
      log_write("rootfs: no viable root filesystem on any disk or ramdisk", FILESYS, LOG_FATAL);
      return -1;
    }
  }

  /* The live extension belongs to a live root only: an installed system must
   * not start depending on whichever ISO happens to be in the drive. */
  if (ramdisk_is_root)
    mount_live_extension(mb2_addr);
  else
    reclaim_ramdisk(mb2_addr);

  mount_removable_volumes();
  return 0;
}
