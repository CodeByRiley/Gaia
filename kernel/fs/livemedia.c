/* The extended filesystem of a streamed live boot. See livemedia.h.
 *
 * Only as much ISO9660 as locating one file needs lives here: the primary
 * volume descriptor and directory records, plain ISO names (Rock Ridge is
 * ignored; the path is fixed and 8.3-clean). Serving files from the ISO tree
 * itself would need a whole read-only filesystem backend; storing the
 * extended tree as a FAT image instead reuses the bounded block-based FAT
 * driver, keeps long names and case without Rock Ridge, and gives a future
 * installer an image it can copy onto a partition as is.
 */
#include <arch/syscall_abi.h>
#include <drivers/storage/block.h>
#include <drivers/storage/blockdev.h>
#include <fs/fat/fat_vfs.h>
#include <fs/livemedia.h>
#include <fs/vfs/vfs.h>
#include <memory/heap.h>
#include <memory/pmm.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

#define ISO_BLOCK 2048u
#define ISO_SECTORS_PER_BLOCK (ISO_BLOCK / BLOCK_SECTOR_SIZE)
#define ISO_PVD_BLOCK 16u
#define ISO_VOLSET_OFFSET 190u
#define ISO_VOLSET_LENGTH 128u
#define ISO_ROOT_RECORD_OFFSET 156u
#define ISO_FLAG_DIRECTORY 0x02u
#define ISO_FLAG_MULTI_EXTENT 0x80u
/* A directory bigger than this is not one GRUB's tree made. */
#define ISO_DIRECTORY_MAX (1u << 20)

#define LIVE_VOLUME_NAME "live0"
static const char *const image_path[] = {"BOOT", "EXTENDED.IMG"};

/* The image as a block device: a window of the medium's sectors. Static
 * because the mount borrows it until the machine stops. */
static struct live_slice {
  struct block_device device;
  struct block_device medium;
  u64 first;
} slice;

static int slice_read(void *context, u64 lba, u32 count, void *buffer) {
  const struct live_slice *s = context;
  return block_read(&s->medium, s->first + lba, count, buffer);
}

static u32 le32(const u8 *at) {
  return (u32)at[0] | ((u32)at[1] << 8) | ((u32)at[2] << 16) | ((u32)at[3] << 24);
}

static int read_block(const struct block_device *device, u32 block, u8 *out) {
  return block_read(device, (u64)block * ISO_SECTORS_PER_BLOCK, ISO_SECTORS_PER_BLOCK, out);
}

static char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }

/* Does the space-padded identifier field equal `id`, ignoring case? */
static int field_matches(const u8 *field, usize length, const char *id) {
  usize at = 0;
  for (; id[at]; at++)
    if (at >= length || upper((char)field[at]) != upper(id[at]))
      return 0;
  for (; at < length; at++)
    if (field[at] != ' ' && field[at] != 0)
      return 0;
  return 1;
}

/* An ISO name "EXTENDED.IMG;1" (or "BOOT", or "README." with an empty
 * extension) against a wanted component, ignoring case and version. */
static int name_matches(const u8 *name, usize length, const char *want) {
  for (usize i = 0; i < length; i++)
    if (name[i] == ';') {
      length = i;
      break;
    }
  if (length && name[length - 1] == '.')
    length--;
  usize at = 0;
  for (; at < length; at++)
    if (!want[at] || upper((char)name[at]) != upper(want[at]))
      return 0;
  return want[at] == 0;
}

/* Find `want` in the directory at [extent, extent + size). Fills the
 * record's extent, size and flags. 0, -ENOENT or -EIO. */
static int find_record(const struct block_device *device, u8 *block, u32 extent, u32 size,
                       const char *want, u32 *out_extent, u32 *out_size, u8 *out_flags) {
  if (size > ISO_DIRECTORY_MAX)
    return -EIO;
  for (u32 offset = 0; offset < size; offset += ISO_BLOCK) {
    if (read_block(device, extent + offset / ISO_BLOCK, block) != 0)
      return -EIO;
    for (u32 at = 0; at < ISO_BLOCK;) {
      u8 length = block[at];
      if (!length)
        break; /* records never straddle a block: the rest is padding */
      if (length < 34 || at + length > ISO_BLOCK || 33u + block[at + 32] > length)
        return -EIO;
      if (name_matches(block + at + 33, block[at + 32], want)) {
        *out_extent = le32(block + at + 2);
        *out_size   = le32(block + at + 10);
        *out_flags  = block[at + 25];
        return 0;
      }
      at += length;
    }
  }
  return -ENOENT;
}

/* Is `device` the medium carrying `id`? 1, 0, or -EIO when unreadable. */
static int is_medium(const struct block_device *device, u8 *block, const char *id) {
  if (device->sectors < (u64)(ISO_PVD_BLOCK + 1) * ISO_SECTORS_PER_BLOCK)
    return 0;
  if (read_block(device, ISO_PVD_BLOCK, block) != 0)
    return -EIO;
  if (block[0] != 1 || memcmp(block + 1, "CD001", 5) != 0 || block[6] != 1)
    return 0;
  if (block[128] != (u8)ISO_BLOCK || block[129] != (u8)(ISO_BLOCK >> 8))
    return 0;
  return field_matches(block + ISO_VOLSET_OFFSET, ISO_VOLSET_LENGTH, id);
}

/* Locate the image on a medium whose PVD is in `block`. */
static int locate_image(const struct block_device *device, u8 *block, u32 *extent, u32 *size) {
  u32 at  = le32(block + ISO_ROOT_RECORD_OFFSET + 2);
  u32 len = le32(block + ISO_ROOT_RECORD_OFFSET + 10);
  u8 flags = ISO_FLAG_DIRECTORY;
  for (usize i = 0; i < sizeof(image_path) / sizeof(image_path[0]); i++) {
    if (!(flags & ISO_FLAG_DIRECTORY))
      return -ENODEV;
    int result = find_record(device, block, at, len, image_path[i], &at, &len, &flags);
    if (result != 0)
      return result == -ENOENT ? -ENODEV : result;
  }
  /* One extent, so the file is one run of blocks: an image over 4 GiB would
   * need multi-extent records, which xorriso writes and this does not follow. */
  if ((flags & (ISO_FLAG_DIRECTORY | ISO_FLAG_MULTI_EXTENT)) || len < BLOCK_SECTOR_SIZE ||
      len % BLOCK_SECTOR_SIZE)
    return -ENODEV;
  if ((u64)at * ISO_SECTORS_PER_BLOCK + len / BLOCK_SECTOR_SIZE > device->sectors)
    return -EIO;
  *extent = at;
  *size   = len;
  return 0;
}

/* Walk published volumes, optical drives first: that is where a booted ISO
 * almost always is, and a match there ends the search before any disk is
 * read. Partitions and partitioned disks cannot hold an ISO at sector 0. */
static int find_medium(const char *id, u8 *block, struct block_device *out, char *name) {
  int unreadable = 0;
  for (int pass = 0; pass < 2; pass++) {
    struct blockdev_info info;
    for (usize i = 0; blockdev_describe(i, &info) == 0; i++) {
      int optical = (info.flags & BLOCKDEV_OPTICAL) != 0;
      if (optical != (pass == 0) || (info.flags & (BLOCKDEV_PARTITION | BLOCKDEV_PARTITIONED)))
        continue;
      struct block_device device;
      if (blockdev_lookup(info.name, &device) != 0)
        continue;
      int match = is_medium(&device, block, id);
      if (match < 0) {
        log_write_string("live: cannot read volume descriptor on", info.name, FILESYS, LOG_WARN);
        unreadable = 1;
        continue;
      }
      if (!match)
        continue;
      *out = device;
      strcpy(name, info.name);
      return 0;
    }
  }
  return unreadable ? -EIO : -ENOENT;
}

static char live_medium[BLOCKDEV_NAME_MAX];

const char *livemedia_medium(void) { return live_medium; }

int livemedia_mount(const char *id) {
  if (!id || !*id)
    return -EINVAL;
  u8 *block = kmalloc(ISO_BLOCK);
  if (!block)
    return -ENOMEM;
  char medium_name[BLOCKDEV_NAME_MAX];
  struct block_device medium;
  int result = find_medium(id, block, &medium, medium_name);
  if (result != 0) {
    kfree(block);
    log_write_string("live: boot medium not found, id", id, FILESYS, LOG_WARN);
    log_write_string("live: search reason", kernel_errno_string(result), FILESYS, LOG_WARN);
    return result;
  }
  log_write_string("live: boot medium is", medium_name, FILESYS, LOG_INFO);
  memcpy(live_medium, medium_name, sizeof(live_medium));
  live_medium[sizeof(live_medium) - 1] = 0;

  u32 extent = 0, size = 0;
  result     = locate_image(&medium, block, &extent, &size);
  kfree(block);
  if (result != 0) {
    log_write_string("live: no usable /boot/extended.img on", medium_name, FILESYS, LOG_WARN);
    log_write_string("live: image reason", kernel_errno_string(result), FILESYS, LOG_WARN);
    return result;
  }

  slice.medium = medium;
  slice.first  = (u64)extent * ISO_SECTORS_PER_BLOCK;
  slice.device = (struct block_device){
      .context = &slice, .sectors = size / BLOCK_SECTOR_SIZE, .read = slice_read};
  /* Published so the mount table can name its source; as a PARTITION it is
   * never offered as a root or a /usbN volume. */
  result = blockdev_register(LIVE_VOLUME_NAME, &slice.device, slice.first, BLOCKDEV_PARTITION);
  if (result != 0 && result != -EEXIST) {
    log_write_string("live: cannot publish image", kernel_errno_string(result), FILESYS, LOG_WARN);
    return result;
  }

  u64 frames_before = pmm_used_frames();
  result            = vfs_attach(LIVEMEDIA_MOUNTPOINT, FAT_VFS_NAME, &slice.device);
  u64 frames_after  = pmm_used_frames();
  if (result != 0) {
    log_write_string("live: extended image will not mount", kernel_errno_string(result), FILESYS,
                     LOG_WARN);
    return result;
  }
  result = vfs_set_underlay(LIVEMEDIA_MOUNTPOINT);
  if (result != 0) {
    log_write_string("live: cannot layer image under root", kernel_errno_string(result), FILESYS,
                     LOG_WARN);
    vfs_unmount(LIVEMEDIA_MOUNTPOINT);
    return result;
  }
  log_write_fmt(FILESYS, LOG_INFO,
                "live: %s:/boot/extended.img (%u MiB at block %u) mounted read-only at %s "
                "under / (%u KiB, %u MiB free RAM)",
                medium_name, (unsigned)(size >> 20), (unsigned)extent, LIVEMEDIA_MOUNTPOINT,
                (unsigned)(frames_after > frames_before ? (frames_after - frames_before) * 4 : 0),
                (unsigned)(pmm_free_frames() / 256));
  return 0;
}
